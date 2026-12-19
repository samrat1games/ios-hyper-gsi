/*
 * Qualcomm Bluetooth on a QUP GENI UART: power, the UART, H4 identification and, a level further, the controller
 * handed to Darwin (board/bt_host.c: bluetoothd's service, nodes, Skywalk channel and kernel control), H4
 * packets either way through the UART. Before it is handed over it is given the firmware bluetooth { } names, the
 * phone's own patch and configuration (board/bt_qca.h); without them it runs what its ROM has.
 * Wiring and resource names come from bluetooth { } and the SoC file. Register layouts and HCI
 * framing: Linux drivers/tty/serial/qcom_geni_serial.c, drivers/soc/qcom/qcom-geni-se.c,
 * drivers/pinctrl/qcom/pinctrl-spmi-gpio.c and drivers/bluetooth/btqca.{c,h}.
 * Inspect before powering; refuse a non-UART SE, a busy engine, or an unsupported PMIC arbiter.
 */
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <pexpert/pexpert.h>
#include <sys/board/bt.h>
#include <sys/board/input.h>
#include <sys/errno.h>

#include "kernel.h"
#include "board.h"
#include "mmio.h"
#include "time.h"
#include "log.h"
#include "cmd_db.h"
#include "spmi.h"
#include "bt_hci.h"
#include "bt_qca.h"
#include "kconfig.h"

static vm_offset_t se, gcc, tlmm, wrapper, db, rsc_base, enable_read, enable_write;
static bool returning, enable_changed, uart_changed, pins_changed, rcg_changed;
static uint32_t added_votes, rail[8], rf_clock, saved_rcg[5], saved_pins[5];
static unsigned rails_added;
static bool rf_added;
static bool wlan_changed;
static bool peri_loaded;                /* (popsicle) the PERI core runs its patch: in-band sleep's bytes may come (peri_start) */
static volatile bool bringing_up;       /* the thread below is at work: the chip's other half is not to be powered meanwhile */
bool hakios_bt_uart_busy(void);

/* board/pcie.c (the Wi-Fi half of the same chip, nw=1) waits for this: BT_EN's pulse and the downloads come first, as on 16.5 */
bool
hakios_bt_uart_busy(void)
{
	return bringing_up;
}
static uint32_t saved_wlan_en[2];       /* bluetooth { } wlan-en, as found: its configuration, its output level */
static uint32_t rx_poll_us = 100;       /* how often the receive FIFO is looked at: 1 ms once the controller is Darwin's */
/* how much of the clock controller is mapped: SM8850 has QUP wrapper 3's engine clocks at 0xa86xx (the iOS 16.5 port's
 * GCC_SIZE); tools/boards.py holds bluetooth { } to offsets below it */
#define BT_GCC_WINDOW 0xb0000UL
#define W (&hakios_board()->bluetooth)
#define HAKIOS_TLMM tlmm
#include "tlmm.h"

/* RPMh's shared polling helper must spin, never sleep, when the other cores have been stopped. */
static void
bt_wait_us(uint32_t us)
{
	if (returning) {
		spin_us(us);
	} else {
		sleep_us(us);
	}
}
#define sleep_us bt_wait_us
#include "rpmh.h"
#undef sleep_us

#define SE(r) (se + (r))
#define RCG(r) (gcc + W->clock_source + (r))
#define VOTE (gcc + W->vote_register)
#define START (1u << 27)
#define M_DONE 1u
#define M_ERRORS 0x3300002eu  /* command failure, overrun, illegal command, command abort */
#define M_CANCELLED (1u << 4)
#define M_ABORTED (1u << 5)
#define S_ERRORS 0x3300002eu

static bool
rpmh_write(const uint32_t *address, const uint32_t *data, unsigned count)
{
	const char *problem;

	if (!returning) {
		hakios_rpmh_lock();
	}
	problem = hakios_rpmh_send_rsc(rsc_base, hakios_board()->rpmh.tcs_offset, address, data, count);
	if (!returning) {
		hakios_rpmh_unlock();
	}
	if (problem) {
		hakios_say("bt-uart: RPMh: %s\n", problem);
	}
	return problem == NULL;
}

static bool
pmic_write(uint8_t reg, uint8_t value)
{
	const char *problem;

	if (!returning) {
		hakios_spmi_lock();
	}
	problem = hakios_spmi_write(enable_write, reg, value);
	if (!returning) {
		hakios_spmi_unlock();
	}
	if (problem) {
		hakios_say("bt-uart: enable GPIO write %#x: %s\n", reg, problem);
	}
	return problem == NULL;
}

/* Every resource is resolved and type-checked before the first regulator vote. */
static bool
resources(void)
{
	const struct cmd_db_header *header = (const struct cmd_db_header *)db;

	if (!hakios_cmd_db_valid(header)) {
		hakios_say("bt-uart: invalid command database\n");
		return false;
	}
	for (unsigned i = 0; i <= W->supply_count; i++) {
		const char *name = i == W->supply_count ? W->rf_clock : W->supplies[i];
		uint32_t address = hakios_cmd_db_address(header, hakios_board()->rpmh.cmd_db_size, name);

		hakios_say("bt-uart: resource %s at %#x\n", name, address);
		if (!address || ((address >> 16) & 15) != 4) {
			hakios_say("bt-uart: resource is not VRM; stopping\n");
			return false;
		}
		if (i == W->supply_count) {
			rf_clock = address;
		} else {
			rail[i] = address;
		}
	}
	return true;
}

/* The engine's three clocks running (the halt registers bluetooth { } names: bit 31 is set while a clock is off) */
static bool
engine_clocked(void)
{
	for (unsigned i = 0; i < 3; i++) {
		if (rd(gcc + W->clocks[i]) & (1u << 31)) {
			return false;
		}
	}
	return true;
}

static bool engine_looked_at;

/* The engine's own registers, read only while it is clocked (a read of a block whose clock is off can hang the bus):
 * a UART's, at rest */
static bool
engine_ready(void)
{
	uint32_t revision = rd(SE(0x68));

	engine_looked_at = true;
	hakios_say("bt-uart: GENI_FW_REVISION_RO %#x (protocol %u), QUP HW version %#x\n",
	    revision, (revision >> 8) & 0xff, rd(wrapper + 4));
	if (((revision >> 8) & 0xff) != 2) {
		hakios_say("bt-uart: SE protocol is not UART (2); stopping\n");
		return false;
	}
	if ((rd(SE(0x40)) & 0x1001) || (rd(SE(0x64)) & 1) || (rd(SE(0x800)) & 0xfffffff)) {
		hakios_say("bt-uart: SE busy, TX FIFO not empty or FIFO interface disabled; stopping\n");
		return false;
	}
	return true;
}

static bool
inspect(void)
{
	struct hakios_spmi arb = { 0 };         /* (all of it set by hakios_spmi_map; a compiler that cannot see so is told) */
	bool mapped = W->enable_bus == 1 ? hakios_spmi_map_bus1(&arb) : hakios_spmi_map(&arb);
	static const uint8_t regs[] = { 0x05, 0x40, 0x41, 0x42, 0x44, 0x45, 0x46 };

	hakios_say("bt-uart: GCC votes %#x, halt %#x %#x %#x; RCG cmd %#x cfg %#x\n", rd(VOTE),
	    rd(gcc + W->clocks[0]), rd(gcc + W->clocks[1]), rd(gcc + W->clocks[2]), rd(RCG(0)), rd(RCG(4)));
	for (unsigned i = 0; i < 5; i++) {
		unsigned pin = i == 4 ? W->sw_ctrl : W->uart_pins[i];

		saved_pins[i] = rd(GPIO_CFG(pin));
		hakios_say("bt-uart: gpio%u cfg %#x level %u\n", pin, saved_pins[i], gpio_get(pin));
	}
	if (!engine_clocked()) {
		hakios_say("bt-uart: the serial engine's clocks are off: its registers are read once they are on, not before\n");
	} else if (!engine_ready()) {
		return false;
	}
	if (!mapped) {
		hakios_say("bt-uart: unsupported SPMI arbiter version %#x%s; stopping\n", arb.version, W->enable_bus == 1 ?
		    " for the enable GPIO's bus 1 (version 8, and spmi { } cnfg-bus1, wanted)" : "");
		return false;
	}
	for (unsigned n = 0; n < arb.channels; n++) {
		if (SPMI_ID_OF(hakios_spmi_channel_map(&arb, n)) == W->enable_ppid &&
		    hakios_spmi_channel_owner(&arb, n) == arb.system) {
			enable_read = hakios_spmi_observer(&arb, n);
			enable_write = hakios_spmi_map_write(&arb, n);
			hakios_say("bt-uart: enable GPIO PPID %#x: channel %u of the arbiter (SPMI bus %u)\n", W->enable_ppid,
			    arb.first + n, W->enable_bus);
			break;
		}
	}
	if (!enable_read || !enable_write) {
		hakios_say("bt-uart: no owned enable GPIO channel for PPID %#x (SPMI bus %u, %u channels)\n", W->enable_ppid,
		    W->enable_bus, arb.channels);
		return false;
	}
	for (unsigned i = 0; i < sizeof(regs); i++) {
		uint8_t value = 0;
		const char *problem;

		hakios_spmi_lock();
		problem = hakios_spmi_read(enable_read, regs[i], &value, 1);
		hakios_spmi_unlock();
		if (problem) {
			hakios_say("bt-uart: enable GPIO read: %s\n", problem);
			return false;
		}
		hakios_say("bt-uart: enable GPIO reg %#x = %#x\n", regs[i], value);
		/* Linux pinctrl-spmi-gpio: LV/MV GPIO subtypes 0x10..0x13. */
		if (i == 0 && (value < 0x10 || value > 0x13)) {
			hakios_say("bt-uart: enable GPIO is not LV/MV; stopping\n");
			return false;
		}
	}
	return resources();
}

/*
 * The radio's RF rail set up through the always-on processor, as Android's Bluetooth driver does from its device tree
 * (bt_peach qcom,pdc_init_table) and the iOS 16.5 port did in every boot whose Bluetooth worked: S2J1 enabled, 876 mV up
 * and down. Only where the mailbox's doorbell is known (board/sm8850_dsp.c: adsp=1, mpss=1 or cell=1; else a data abort).
 * bt_pdc=0: not sent. Nothing of it is undone.
 */
static void
radio_rail(void)
{
	extern bool hakios_sm8850_aop_send(const char *text);   /* board/sm8850_dsp.c */
	static const char *const table[] = {
		"{class: wlan_pdc, ss: rf, res: S2J1.m, enable: 1}", "{class: wlan_pdc, ss: rf, res: S2J1.v, enable: 1}",
		"{class: wlan_pdc, ss: rf, res: S2J1.v, upval: 876}", "{class: wlan_pdc, ss: rf, res: S2J1.v, dwnval: 876}",
	};
	uint32_t wanted = 1, dsp = 0, modem = 0;

	if (!CONFIG_MODEM_SM8850 || !hakios_board_has(HAKIOS_HAS_MODEM_SM8850)) {
		return;
	}
	PE_parse_boot_argn("bt_pdc", &wanted, sizeof(wanted));
	PE_parse_boot_argn("adsp", &dsp, sizeof(dsp));
	if (!PE_parse_boot_argn("mpss", &modem, sizeof(modem)) || modem == 0) {
		PE_parse_boot_argn("cell", &modem, sizeof(modem));
	}
	if (wanted == 0 || (dsp == 0 && modem == 0)) {
		hakios_say("bt-uart: the radio's PDC set-up is not sent (it needs adsp=1 or cell=1, and bt_pdc not 0)\n");
		return;
	}
	for (unsigned i = 0; i < sizeof(table) / sizeof(table[0]); i++) {
		bool taken = hakios_sm8850_aop_send(table[i]);

		hakios_say("bt-uart: PDC \"%s\": %s\n", table[i], taken ? "taken" : "NOT TAKEN");
	}
}

static void uart_pins(void);
static void uart_stop_rx(void);
static bool uart_init(unsigned sampling, bool flow);

static bool
power_on(void)
{
	radio_rail();
	for (unsigned i = 0; i < W->supply_count; i++) {
		uint32_t address[] = { rail[i], rail[i] + 4, rail[i] + 8 };
		uint32_t value[] = { W->supply_mv[i], 1, 7 };

		hakios_say("bt-uart: supply %s %u mV on\n", W->supplies[i], W->supply_mv[i]);
		/* Remember even an unacknowledged request: it may have reached the resource. */
		rails_added = i + 1;
		/*
		 * The mode too (7: an LDO's high-power mode, a buck's PWM), as the iOS 16.5 port -- but not S7F's: it is the UFS's
		 * VCCQ parent as well (the tree's qcom,vccq-parent-supply), and /private/var is on the UFS.
		 */
		if (!rpmh_write(address, value, strncmp(W->supplies[i], "S7F", 3) == 0 ? 2 : 3)) {
			return false;
		}
		sleep_ms(1);
	}
	uint32_t address = rf_clock + 4, value = 1;

	rf_added = true;
	hakios_say("bt-uart: RF clock %s on\n", W->rf_clock);
	if (!rpmh_write(&address, &value, 1)) {
		return false;
	}
	/* Controller power/reset timing from the vendor Bluetooth power sequence. */
	sleep_ms(5);
	/* the UART's pins before BT_EN (the iOS 16.5 port's order): the controller comes up to a TX line at rest (high) and to
	 * our RTS, not to whatever the boot loader left (popsicle: inputs pulled down, a break) */
	pins_changed = true;
	uart_pins();
	uart_stop_rx();                 /* (the loopback's read command: started again by uart_init) */
	if (!uart_init(16, true)) {
		return false;
	}
	if (W->has_wlan_en) {
		/* the chip's other half's enable first (popsicle: TLMM 16): the halves share the chip's power manager, which the
		 * iOS 16.5 port found wants it high before BT_EN, as under Android (its bits above the pull/function/drive/output
		 * fields kept, as that port did) */
		saved_wlan_en[0] = rd(GPIO_CFG(W->wlan_en));
		saved_wlan_en[1] = rd(GPIO_IO(W->wlan_en)) & 2;
		wlan_changed = true;
		gpio_set(W->wlan_en, true);
		wr(GPIO_CFG(W->wlan_en), (saved_wlan_en[0] & ~0x3ffu) | CFG_DRIVE_MA(2) | CFG_OUTPUT);
		sleep_ms(50);
		hakios_say("bt-uart: WLAN_EN (TLMM %u) high: cfg %#x, level %u\n", W->wlan_en, rd(GPIO_CFG(W->wlan_en)),
		    gpio_get(W->wlan_en));
	}
	enable_changed = true;
	hakios_say("bt-uart: BT_EN low for 50 ms\n");
	if (!pmic_write(0x44, 0) || !pmic_write(0x40, 1) || !pmic_write(0x46, 0x80)) {
		return false;
	}
	sleep_ms(50);
	if (!pmic_write(0x44, 0x80)) {
		return false;
	}
	hakios_say("bt-uart: BT_EN high\n");
	/* (sw-ctrl only read: the 16.5 port left the pin as it was, an input) */
	for (unsigned i = 0; i < 200 && !gpio_get(W->sw_ctrl); i++) {
		sleep_ms(1);
	}
	hakios_say("bt-uart: sw-ctrl %s after wait (200 ms maximum)\n", gpio_get(W->sw_ctrl) ? "high" : "low");
	sleep_ms(200);
	return true;
}

static bool
wait_clear(vm_offset_t address, uint32_t mask, unsigned tries)
{
	for (unsigned i = 0; i < tries; i++) {
		if (!(rd(address) & mask)) {
			return true;
		}
		bt_wait_us(10);
	}
	return false;
}

static bool
clocks_on(void)
{
	uint32_t mask = 0;

	for (unsigned i = 0; i < 5; i++) {
		mask |= 1u << W->votes[i];
	}
	added_votes = mask & ~rd(VOTE);
	/* the wrapper's clocks first, the engine's own (the last vote) once its source is set: the iOS 16.5 port's order */
	wr(VOTE, rd(VOTE) | (mask & ~(1u << W->votes[4])));
	for (unsigned i = 0; i < 2; i++) {
		if (!wait_clear(gcc + W->clocks[i], 1u << 31, 1000)) {
			hakios_say("bt-uart: GCC clock %u stays off\n", i);
			return false;
		}
	}
	if (!wait_clear(RCG(0), 1, 500)) {
		hakios_say("bt-uart: RCG already busy\n");
		return false;
	}
	for (unsigned i = 0; i < 5; i++) {
		saved_rcg[i] = rd(RCG(4 * i));
	}
	if (rd(RCG(0x14)) & 1) {
		/* (Linux's SE_CMD_DFSR: the engine's rate is then a level of the DFS table, and what is written here is not used) */
		hakios_say("bt-uart: the engine's clock is in DFS mode (DFSR %#x): its rate may not be the one set here\n",
		    rd(RCG(0x14)));
	}
	rcg_changed = true;
	/* 300 MHz * 384/15625 = 7,372,800 Hz, undivided, dual-edge MND; the configuration's other bits (20: the hardware's
	 * own clock control) as they are, as the 16.5 port (its boots read back CFG 0x102600) */
	wr(RCG(8), 384);
	wr(RCG(12), (~(15625u - 384)) & 0xffff);
	wr(RCG(16), (~15625u) & 0xffff);
	wr(RCG(4), (saved_rcg[1] & ~0x371fu) | (6 << 8) | (2 << 12));
	wr(RCG(0), rd(RCG(0)) | 1);
	if (!wait_clear(RCG(0), 1, 500)) {
		hakios_say("bt-uart: RCG update timed out (cmd %#x cfg %#x)\n", rd(RCG(0)), rd(RCG(4)));
		return false;
	}
	wr(VOTE, rd(VOTE) | mask);
	if (!wait_clear(gcc + W->clocks[2], 1u << 31, 1000)) {
		hakios_say("bt-uart: GCC clock 2 (the engine's) stays off (%#x)\n", rd(gcc + W->clocks[2]));
		return false;
	}
	hakios_say("bt-uart: GCC clocks on, SE source 7372800 Hz (cmd %#x cfg %#x, halt %#x %#x %#x)\n", rd(RCG(0)), rd(RCG(4)),
	    rd(gcc + W->clocks[0]), rd(gcc + W->clocks[1]), rd(gcc + W->clocks[2]));
	return true;
}

/* the UART's four pins (CTS RTS TX RX) given to the engine */
static void
uart_pins(void)
{
	for (unsigned i = 0; i < 4; i++) {
		/* (the pulls and bit 12, EGPIO_ENABLE, where the board says: the iOS 16.5 port had popsicle's so, Android's "active") */
		wr(GPIO_CFG(W->uart_pins[i]), (W->has_pulls ? W->uart_pulls[i] : PULL_NONE) | CFG_FUNCTION(W->uart_function) |
		    CFG_DRIVE_MA(2) | (W->uart_egpio ? 1u << 12 : 0));
	}
	hakios_say("bt-uart: the UART's pins to the engine: cfg %#x %#x %#x %#x, levels %u %u %u %u\n", rd(GPIO_CFG(W->uart_pins[0])),
	    rd(GPIO_CFG(W->uart_pins[1])), rd(GPIO_CFG(W->uart_pins[2])), rd(GPIO_CFG(W->uart_pins[3])), gpio_get(W->uart_pins[0]),
	    gpio_get(W->uart_pins[1]), gpio_get(W->uart_pins[2]), gpio_get(W->uart_pins[3]));
}

static bool
uart_init(unsigned sampling, bool flow)
{
	uint32_t depth = (rd(SE(0xe24)) >> 16) & 0x3f;
	unsigned div = 7372800 / (115200 * sampling);

	if (depth < 4 || ((rd(SE(0xe24)) >> 24) & 0x3f) != 32) {
		hakios_say("bt-uart: unsupported TX FIFO geometry %#x\n", rd(SE(0xe24)));
		return false;
	}
	uint32_t rx_depth = (rd(SE(0xe28)) >> 16) & 0x3f;

	if (rx_depth < 4) {
		hakios_say("bt-uart: unsupported RX FIFO geometry\n");
		return false;
	}
	uart_changed = true;
	wr(SE(0xe18), 0);                 /* GSI events off, FIFO mode */
	wr(SE(0x618), 0xffffffff);
	wr(SE(0x648), 0xffffffff);
	wr(SE(0xc44), 0xffffffff);
	wr(SE(0xd44), 0xffffffff);
	wr(SE(0x28), rd(SE(0x28)) | 0x7f);
	wr(SE(0xe30), rd(SE(0xe30)) | 0xf);
	wr(SE(0x24), 0x7f);
	wr(SE(0x20), 1);
	wr(SE(0x258), rd(SE(0x258)) & ~1u);
	wr(SE(0x810), rx_depth - 3);
	wr(SE(0x814), rx_depth - 2);
	wr(SE(0x80c), 0);                 /* TX watermark */
	wr(SE(0xe1c), 0xf);
	wr(SE(0x614), 0x7fc0007f);
	wr(SE(0x644), 0x7fc0007f);
	wr(SE(0x22c), 0);
	wr(SE(0x25c), flow ? 0 : 2);      /* UART_CTS_MASK clear: hardware flow control; set: CTS ignored */
	wr(SE(0x268), 8);
	wr(SE(0x26c), 0);
	wr(SE(0x280), 0);
	wr(SE(0x28c), 8);
	wr(SE(0x294), 160);
	wr(SE(0x2a4), 0);
	wr(SE(0x2a8), 0);
	wr(SE(0x2ac), 0);
	/* four bytes a word, lowest first: start bits 0,8,16,24; direction=0, length=7, stop on entry 3
	 * (geni_se_config_packing(8, 4, false), the 16.5 port's values; start bits 7,15,23,31 go with direction=1 and shifted
	 * every byte by seven bits: 2026-11-25, loopback bytes came back different, no answer to HCI_Reset) */
	wr(SE(0x260), 0x0004380e);
	wr(SE(0x264), 0x000c3e0e);
	wr(SE(0x284), 0x0004380e);
	wr(SE(0x288), 0x000c3e0e);
	wr(SE(0x254), 0);
	wr(SE(0x7c), 0);
	wr(SE(0x48), (div << 4) | 1);
	wr(SE(0x4c), (div << 4) | 1);
	wr(SE(0x630), START);             /* UART_START_READ, once for both commands */
	hakios_say("bt-uart: UART 115200 8N1, %s, sampling %u divider %u, RX started\n", flow ? "CTS/RTS" : "no flow control",
	    sampling, div);
	return true;
}

/*
 * A transmit that went wrong part way (the FIFO stayed full, an error, no done): the engine's command cancelled, or
 * aborted when it will not cancel, and its interrupts taken, so that the next command starts on an engine at rest --
 * not on one still busy with this one, whose words would go out as the rest of it. false.
 */
static bool
transmit_failed(void)
{
	wr(SE(0x604), 1u << 2);                 /* M_GENI_CMD_CTRL: cancel */
	for (unsigned i = 0; i < 100 && !(rd(SE(0x610)) & M_CANCELLED); i++) {
		sleep_us(10);
	}
	if (!(rd(SE(0x610)) & M_CANCELLED)) {
		wr(SE(0x604), 1u << 1);         /* abort */
		for (unsigned i = 0; i < 100 && !(rd(SE(0x610)) & M_ABORTED); i++) {
			sleep_us(10);
		}
	}
	wr(SE(0x618), 0xffffffff);
	return false;
}

/*
 * What the controller sends while a packet of ours goes out (a full A2DP packet takes 90 ms, the receive FIFO holds 16):
 * taken out of the FIFO meanwhile, kept here until receive_byte() comes for it. Its RTS is our only other brake, and the
 * 16.5 port read in a thread of its own.
 */
static uint8_t rx_kept[4096];
static unsigned rx_kept_head, rx_kept_count;

/* a word out of the receive FIFO: how many bytes of it are valid (its lowest first), 0: none there */
static unsigned
fifo_word(uint32_t *word)
{
	static unsigned said;
	uint32_t status = rd(SE(0x804)), words = status & 0x1ffffff;
	unsigned valid = 4;

	if (words == 0) {
		return 0;
	}
	if (words == 1 && (status & (1u << 31)) && ((status >> 28) & 7) != 0) {
		valid = (status >> 28) & 7;
	}
	*word = rd(SE(0x780));
	if (valid > 4) {
		/* (taken out all the same: left in the FIFO, it would stop every read after it) */
		if (said++ < 4) {
			hakios_say("bt-uart: the RX FIFO's last word said to hold %u bytes of 4: thrown away\n", valid);
		}
		return 0;
	}
	return valid;
}

static void
drain(void)
{
	uint32_t word, irq;
	unsigned n;

	while (rx_kept_count + 4 <= sizeof(rx_kept) && (n = fifo_word(&word)) != 0) {
		for (; n > 0; n--, word >>= 8) {
			rx_kept[(rx_kept_head + rx_kept_count++) % sizeof(rx_kept)] = (uint8_t)word;
		}
	}
	if ((irq = rd(SE(0x640))) != 0) {
		wr(SE(0x648), irq);
	}
}

/* how long a packet's bytes may take to go out (2 s): the controller's RTS pauses us, and a packet that does not go out
 * whole ends Bluetooth until a restart (controller_send) */
#define TX_WAIT_US 2000000u

/*
 * One wait while the transmit FIFO holds WORDS: as long as they take at 115200 baud (a word is 347 us), between 0.1 and 2 ms --
 * a fixed 100 us had the sound's line (9700 bytes/s: busy nearly all the time) wake this core up ten thousand times a second.
 * The receive FIFO (popsicle 48 words, 16 ms of the line) is emptied at each. How long it was is added to *WAITED.
 */
static void
transmit_wait(uint32_t words, uint32_t *waited)
{
	uint32_t us = words * 347u;

	us = us < 100 ? 100 : us > 2000 ? 2000 : us;
	drain();
	sleep_us(us);
	*waited += us;
}

static bool
transmit(const uint8_t *bytes, unsigned length)
{
	uint32_t depth = (rd(SE(0xe24)) >> 16) & 0x3f;  /* (at least four words: uart_init() refused fewer) */

	wr(SE(0x618), 0xffffffff);
	wr(SE(0x270), length);
	wr(SE(0x600), START);
	/* A word at a time, each once the FIFO has room for it: a packet of Darwin's is longer than the FIFO. */
	for (unsigned i = 0; i < length; i += 4) {
		uint32_t word = 0;

		for (unsigned j = 0; j < 4 && i + j < length; j++) {
			word |= (uint32_t)bytes[i + j] << (8 * j);
		}
		for (uint32_t waited = 0; (rd(SE(0x800)) & 0xfffffff) >= depth;) {
			if (waited >= TX_WAIT_US) {
				hakios_say("bt-uart: TX FIFO stays full (status %#x, CTS %u)\n", rd(SE(0x800)), gpio_get(W->uart_pins[0]));
				return transmit_failed();
			}
			transmit_wait(depth / 4, &waited);
		}
		wr(SE(0x700), word);
	}
	/* (at 115200 baud a byte takes 87 us: the longest packet's last word leaves in about 90 ms) */
	for (uint32_t waited = 0; waited < TX_WAIT_US;) {
		uint32_t status = rd(SE(0x610));

		if (status & M_ERRORS) {
			hakios_say("bt-uart: TX error %#x\n", status);
			return transmit_failed();
		}
		if (status & M_DONE) {
			wr(SE(0x618), status);
			return true;
		}
		transmit_wait(rd(SE(0x800)) & 0xfffffff, &waited);
	}
	hakios_say("bt-uart: TX timed out (TX FIFO %#x, CTS %u)\n", rd(SE(0x800)), gpio_get(W->uart_pins[0]));
	return transmit_failed();
}

/* Keep unused bytes of a FIFO word, including when two H4 events share that word. */
static uint32_t rx_word;
static unsigned rx_left;

/*
 * A byte from the controller: one the FIFO's last word still holds whatever the time, else one that comes before
 * DEADLINE. (The deadline is the wait's measure: a count of tries was, and gave up after half a second whatever the
 * deadline said. The tries left are a backstop for a clock that does not move.)
 */
static bool
receive_byte(uint8_t *byte, uint64_t deadline)
{
	for (unsigned tries = 0; tries < 1000000; tries++) {
		uint32_t irq;

		if (rx_left) {
			*byte = (uint8_t)rx_word;
			rx_word >>= 8;
			rx_left--;
			return true;
		}
		if (rx_kept_count) {            /* (what drain() took out, before what the FIFO holds now) */
			*byte = rx_kept[rx_kept_head];
			rx_kept_head = (rx_kept_head + 1) % sizeof(rx_kept);
			rx_kept_count--;
			return true;
		}
		irq = rd(SE(0x640));

		if (irq) {
			wr(SE(0x648), irq);
			if (irq & S_ERRORS) {
				hakios_say("bt-uart: RX error %#x\n", irq);
				return false;
			}
		}
		if ((rx_left = fifo_word(&rx_word)) != 0) {
			continue;
		}
		if (now_us() >= deadline) {
			return false;
		}
		sleep_us(rx_poll_us);
	}
	return false;
}

/* What the engine and its lines say, for a log read afterwards. */
static void
uart_state(const char *when)
{
	hakios_say("bt-uart: %s: M_IRQ %#x S_IRQ %#x TX FIFO %#x RX FIFO %#x status %#x; RCG cfg %#x m %#x n %#x d %#x; "
	    "lines CTS %u RFR %u TX %u RX %u\n", when, rd(SE(0x610)), rd(SE(0x640)), rd(SE(0x800)), rd(SE(0x804)),
	    rd(SE(0x40)), rd(RCG(4)), rd(RCG(8)), rd(RCG(12)), rd(RCG(16)), gpio_get(W->uart_pins[0]),
	    gpio_get(W->uart_pins[1]), gpio_get(W->uart_pins[2]), gpio_get(W->uart_pins[3]));
}

/* Stop the read command and empty the receive FIFO, so the next configuration starts clean. */
static void
uart_stop_rx(void)
{
	wr(SE(0x634), 1u << 2);         /* S_CMD_CTRL: cancel */
	bt_wait_us(2000);
	for (unsigned i = 0; i < 64 && (rd(SE(0x804)) & 0x1ffffff); i++) {
		(void)rd(SE(0x780));
	}
	wr(SE(0x648), 0xffffffff);
	rx_word = 0;
	rx_left = 0;
	rx_kept_head = rx_kept_count = 0;
}

/* The engine's own loopback (TX to RX, RFR to CTS): whether sending and receiving work at all. */
static void
uart_loopback(void)
{
	static const uint8_t probe[] = { 0x55, 0xa5, 0x0f, 0xf0, 0x3c };
	uint8_t back[sizeof(probe)];
	uint64_t deadline;
	unsigned got = 0;

	wr(SE(0x22c), 3);
	bt_wait_us(1000);
	if (transmit(probe, sizeof(probe))) {
		deadline = now_us() + 100000;
		while (got < sizeof(probe) && receive_byte(&back[got], deadline)) {
			got++;
		}
	}
	wr(SE(0x22c), 0);
	/* (said, and nothing more: the controller may answer whatever the engine's own loop gave back) */
	if (got == sizeof(probe) && !memcmp(back, probe, sizeof(probe))) {
		hakios_say("bt-uart: loopback: %u of %u bytes back, the same\n", got, (unsigned)sizeof(probe));
	} else {
		char line[sizeof(probe) * 3 + 1] = "";
		unsigned at = 0;

		for (unsigned i = 0; i < got; i++) {
			at += (unsigned)snprintf(line + at, sizeof(line) - at, "%02x ", back[i]);
		}
		hakios_say("bt-uart: loopback: %u of %u bytes back, NOT the same: sent 55 a5 0f f0 3c, back %s(packing TX %#x %#x RX %#x "
		    "%#x)\n", got, (unsigned)sizeof(probe), line, rd(SE(0x260)), rd(SE(0x264)), rd(SE(0x284)), rd(SE(0x288)));
	}
	uart_stop_rx();
	wr(SE(0x630), START);
}

static uint32_t
little32(const uint8_t *p)
{
	return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static bool
version_event(const uint8_t *event, unsigned length)
{
	unsigned offset;

	/* btqca EDL response: command response 0, patch/app version response 0x19/2. */
	if (length >= 5 && event[1] == 0xff && event[3] == 0 && (event[4] == 2 || event[4] == 0x19)) {
		offset = 5;
	} else if (length >= 7 && event[1] == 0x0e && event[4] == 0 && event[5] == 0xfc && event[6] == 0) {
		/* Modern command-complete response: status followed by qca_btsoc_version -- or by the request (0x19) and the
		 * length (0x0c) first, as popsicle's says: 04 0e 12 01 00 fc 00 19 0c 1e 00 00 00 58 6d ... */
		offset = length >= 9 && event[7] == 0x19 && event[8] == 0x0c ? 9 : 7;
	} else {
		return false;
	}
	if (length < offset + 12) {
		hakios_say("bt-uart: version response too short (%u bytes)\n", length);
		return false;
	}
	const uint8_t *p = event + offset;

	hakios_say("bt-uart: product id %#x, patch version %#x, ROM version %#x, SoC id %#x\n",
	    little32(p), p[4] | p[5] << 8, p[6] | p[7] << 8, little32(p + 8));
	return true;
}

static bool asleep;              /* the controller said 0xfe last (in-band sleep, with the PERI core patched) */
static unsigned passed_packets, passed_bytes;   /* what was no event, passed over while one was waited for */

/* In-band sleep's bytes: 0xfd, the controller asks leave to send (answered 0xfc); 0xfe, it sleeps; 0xfc, its answer. true when
 * BYTE was one. (The configuration turns in-band sleep off; before it, and after a reset, the controller may still ask.) */
static bool
in_band_sleep(uint8_t byte)
{
	static const uint8_t ack = 0xfc;

	if (byte == 0xfd) {
		(void)transmit(&ack, 1);
	}
	if (byte >= 0xfc && byte <= 0xfe) {
		asleep = byte == 0xfe;
		return true;
	}
	return false;
}

/*
 * One H4 event from the controller by DEADLINE, into EVENT (258 bytes), logged when SAID: its length; 0 when none
 * came in time. What is not an event is passed over: the patched controller's own log (ACL packets on the handle 0x2edc: eight of
 * them around the first HCI_Reset under the 16.5 port), its other core's packets (0x34), in-band sleep's bytes, and the byte 0
 * the line gives while BT_EN rises.
 */
static int
receive_event(uint8_t *event, uint64_t deadline, bool said)
{
	unsigned length = 3;
	uint8_t byte, header[4];

	for (;;) {
		unsigned need, skip;

		if (!receive_byte(&byte, deadline)) {
			return 0;
		}
		if (byte == 4) {
			break;
		}
		need = byte == 2 || byte == 5 || byte == 0x32 ? 4 : byte == 3 || byte == 0x34 ? 3 : 0;
		if (need == 0) {
			if (!in_band_sleep(byte) && passed_bytes++ < 8) {
				hakios_say("bt-uart: a byte %#x where a packet was to begin: passed over\n", byte);
			}
			if (now_us() >= deadline) {
				return 0;
			}
			continue;
		}
		for (unsigned i = 0; i < need; i++) {
			if (!receive_byte(&header[i], deadline)) {
				return 0;
			}
		}
		/* ACL, ISO: handle 2, length 2; SCO: handle 2, length 1; 0x34: host, event, length */
		skip = need == 4 ? header[2] | (unsigned)header[3] << 8 : header[2];
		if (byte == 5) {
			skip &= 0x3fff;
		}
		while (skip-- > 0) {
			if (!receive_byte(&byte, deadline)) {
				return 0;
			}
		}
		passed_packets++;
	}
	event[0] = 4;
	for (unsigned i = 1; i < length; i++) {
		if (!receive_byte(&event[i], deadline)) {
			return 0;
		}
		if (i == 2) {
			length += event[2];
		}
	}
	/* Log bounded chunks so neither log's line buffer can truncate an event. */
	for (unsigned i = 0; said && i < length; i += 16) {
		char line[16 * 3 + 1];
		unsigned at = 0;

		for (unsigned j = i; j < length && j < i + 16; j++) {
			at += (unsigned)snprintf(line + at, sizeof(line) - at, "%02x ", event[j]);
		}
		hakios_say("bt-uart: H4 event +%u: %s\n", i, line);
	}
	return (int)length;
}

static bool
wait_event(bool version, unsigned wait_ms)
{
	uint8_t event[258];
	uint64_t deadline = now_us() + wait_ms * 1000ull;
	static const uint8_t reset[] = { 4, 0x0e, 4, 1, 3, 0x0c, 0 };

	/* A peer flooding unrelated events cannot extend the deadline or the event budget. */
	for (unsigned n = 0; n < 32; n++) {
		int length = receive_event(event, deadline, true);

		if (length == 0) {
			break;
		}
		if (version ? version_event(event, (unsigned)length) : ((unsigned)length == sizeof(reset) && !memcmp(event, reset, sizeof(reset)))) {
			return true;
		}
	}
	hakios_say("bt-uart: %s response timed out (%u ms/event budget; %u packets, %u bytes passed over)\n", version ? "getver" : "reset",
	    wait_ms, passed_packets, passed_bytes);
	return false;
}

/* ---- the firmware: the patch to the controller's ROM and its configuration (board/bt_qca.h) ------------------- */

extern const uint8_t *hakios_image_file(const char *dir, const char *name, uint64_t *size, int *disk_out);     /* board/image.c */

/* The controller's answer to segment NUMBER: true when it took it. Other events before it are passed over (at most
 * 16, within 2 s: a segment of the patch is written into the controller's RAM before it answers). */
static bool
wait_segment(uint32_t number)
{
	uint8_t event[258];
	uint64_t deadline = now_us() + 2000000;

	for (unsigned n = 0; n < 16; n++) {
		int length = receive_event(event, deadline, false), answer;

		if (length <= 0) {
			break;
		}
		if ((answer = bt_qca_segment_answer(event, (unsigned)length)) != 0) {
			if (answer < 0) {
				hakios_say("bt-uart: segment %u refused (status %#x)\n", number, event[1] == 0xff ? event[5] : event[6]);
			}
			return answer > 0;
		}
	}
	hakios_say("bt-uart: segment %u: no answer within 2 s\n", number);
	return false;
}

/* The file NAME of the board's firmware directory sent to the controller, in segments: true when all were taken */
static bool
download(const char *name)
{
	const char *directory = W->firmware != NULL ? W->firmware : "fw";
	uint64_t size = 0;
	const uint8_t *data = hakios_image_file(directory, name, &size, NULL);
	static uint8_t command[BT_QCA_COMMAND_MOST];
	struct bt_qca_file f;
	uint32_t count;

	if (data == NULL) {
		hakios_say("bt-uart: no /%s/%s in the RAM disks: the controller's firmware is taken from the phone's own "
		    "vendor/firmware (bluetooth { } names it)\n", directory, name);
		return false;
	}
	f = bt_qca_identify(data, size > 0xffffffffu ? 0 : (uint32_t)size);
	if (f.kind == BT_QCA_NOT_ONE) {
		hakios_say("bt-uart: /%s/%s (%llu bytes) is neither a TLV file nor an ELF one\n", directory, name, (unsigned long long)size);
		return false;
	}
	count = bt_qca_segments((uint32_t)size);
	hakios_say("bt-uart: sending /%s/%s: %s, %llu bytes in %u segments (download mode %u, product %#x, ROM build %#x, "
	    "patch %#x)\n", directory, name, f.kind == BT_QCA_PATCH ? "a TLV patch" : f.kind == BT_QCA_NVM ? "a TLV configuration" :
	    "an ELF patch", (unsigned long long)size, count, f.mode, f.product, f.rom_build, f.patch_version);
	for (uint32_t i = 0; i < count; i++) {
		unsigned n = bt_qca_segment(command, sizeof(command), data, (uint32_t)size, i);

		if (n == 0 || !transmit(command, n)) {
			hakios_say("bt-uart: segment %u of /%s/%s not sent\n", i, directory, name);
			return false;
		}
		if (bt_qca_answered(f.mode, (uint32_t)size, i) && !wait_segment(i)) {
			return false;
		}
	}
	hakios_say("bt-uart: /%s/%s taken\n", directory, name);
	return true;
}

/*
 * btqca's 0xfc17, sub-command 0x14 and 0: the patched controller stops sending its own debug log, which comes as ACL
 * packets on a handle bluetoothd never opened (the iOS 16.5 port on popsicle passed over them: "logging off ... 04 0e
 * 05 01 17 fc 00"). Its answer waited for half a second; none is not fatal. False only when the command did not go out
 * whole (the controller is then out of step).
 */
static bool
controller_log_off(void)
{
	static const uint8_t off[] = { 1, 0x17, 0xfc, 2, 0x14, 0 };
	uint8_t event[258];
	uint64_t deadline = now_us() + 500000;
	int length = 0;

	if (!transmit(off, sizeof(off))) {
		hakios_say("bt-uart: the controller's own log: the command did not go out\n");
		return false;
	}
	for (unsigned n = 0; n < 16; n++) {
		length = receive_event(event, deadline, false);
		if (length <= 0 || (length >= 7 && event[1] == 0x0e && event[4] == 0x17 && event[5] == 0xfc)) {
			break;
		}
	}
	if (length >= 7 && event[1] == 0x0e && event[4] == 0x17 && event[5] == 0xfc) {
		hakios_say("bt-uart: the controller's own log off (status %#x)\n", event[6]);
	} else {
		hakios_say("bt-uart: the controller's own log: no answer (left on)\n");
	}
	return true;
}

/* The patch, then the configuration, then HCI_Reset, after which the controller runs what it was given */
static bool
firmware(void)
{
	static const uint8_t reset[] = { 1, 3, 0x0c, 0 };

	/* hundreds of segments with no answer between them: the controller's RTS must pace us, however it answered at first */
	wr(SE(0x25c), 0);
	if (!download(W->rampatch) || (W->nvm != NULL && !download(W->nvm))) {
		return false;
	}
	sleep_ms(100);
	hakios_say("bt-uart: sending HCI_Reset after the firmware\n");
	if (!transmit(reset, sizeof(reset)) || !wait_event(false, 2000)) {
		return false;
	}
	return controller_log_off();
}

/* HCI's Read_BD_ADDR: the address the controller really has (six bytes, the last first on the wire) into ADDRESS */
static bool
controller_address(uint8_t address[6])
{
	static const uint8_t ask[] = { 1, 0x09, 0x10, 0 };
	uint8_t event[258];
	uint64_t deadline = now_us() + 1000000;

	if (!transmit(ask, sizeof(ask))) {
		return false;
	}
	for (unsigned n = 0; n < 16; n++) {
		int length = receive_event(event, deadline, false);

		if (length <= 0) {
			break;
		}
		if (length >= 13 && event[1] == 0x0e && event[4] == 0x09 && event[5] == 0x10 && event[6] == 0) {
			for (unsigned i = 0; i < 6; i++) {
				address[i] = event[12 - i];
			}
			return true;
		}
	}
	return false;
}

/*
 * ---- (popsicle) the chip's PERI core -------------------------------------------------------------------------------------
 *
 * The "Ganges" chip has a third core beside Bluetooth's and Wi-Fi's, PERI, which runs this UART and the coexistence between the
 * halves. Android patches it before Bluetooth's own firmware. Our iOS 16.5 port found its commands (hakios.bt.c, bt_peri=7,
 * 2026-11-05) and THE WI-FI FIRMWARE STOPPED AT ITS FIRST VDEV COMMAND IN EVERY RUN WITHOUT IT; every run that ever scanned had it.
 * Order: the patch (fw/gngperifw20.tlv, 22796 bytes), the NVM (fw/gngperinv20.bin, 741) with in-band sleep off, 115200 baud
 * and deep sleep off, the PERI reset (opcode 0xfff1, sub 3), all before the first HCI_Reset. What 16.5's log shows of a good one:
 * "version before ... 58 6d" (ROM), "after the patch ... 83 89", the reset's answer "34 00 ff 07 f0 01 01 f1 ff 00 03".
 *
 * Bluetooth by itself does not want it: the 16.5 port's everyday boots (bt=5 bt_ios=1) had no PERI patch, and with it in-band
 * sleep is on whatever the NVMs say ("in-band sleep: 21 wakes, 20 sleeps" in the runs that had it).
 * Boot-arg bt_peri=N (default 1 with the Wi-Fi half in the same boot, nw=N, else 0): 0 not done; 1 as 16.5; bits besides, for the Wi-Fi's
 * sleep (untested): 2 the NVM's deep sleep (tag 27) left as the file has it, 4 its in-band sleep (tag 17) as well.
 */
#define PERI_EDL        0xfff0u
#define PERI_GENERIC    0xfff1u

static uint32_t
peri_command(uint16_t opcode, const uint8_t *params, unsigned plen, uint8_t *got, unsigned room, unsigned wait_ms)
{
	static uint8_t cmd[5 + 250];
	uint64_t deadline;
	unsigned n = 0;

	if (plen > sizeof(cmd) - 5) {
		return 0;
	}
	cmd[0] = 0x31;
	cmd[1] = 0x00;
	cmd[2] = (uint8_t)opcode;
	cmd[3] = (uint8_t)(opcode >> 8);
	cmd[4] = (uint8_t)plen;
	memcpy(cmd + 5, params, plen);
	if (!transmit(cmd, 5 + plen) || wait_ms == 0) {
		return 0;
	}
	deadline = now_us() + wait_ms * 1000ull;
	while (n < room && receive_byte(&got[n], deadline)) {
		if (n == 0 && got[0] != 0x34) {
			if (got[0] == 0xfd) {
				static const uint8_t leave = 0xfc;

				(void)transmit(&leave, 1);
			}
			continue;               /* (in-band sleep's bytes, the rest of an earlier answer) */
		}
		n++;
		if (n >= 4 && n >= 4u + got[3]) {
			break;
		}
	}
	return n;
}

static void
peri_say(const char *what, const uint8_t *bytes, unsigned n)
{
	char line[40 * 3 + 1];
	unsigned at = 0;

	line[0] = 0;
	for (unsigned i = 0; i < n && i < 40; i++) {
		at += (unsigned)snprintf(line + at, sizeof(line) - at, "%02x ", bytes[i]);
	}
	hakios_say("bt-uart: PERI %s: %u bytes: %s\n", what, n, line);
}

static bool
peri_send_file(const char *name, const uint8_t *data, uint32_t size, bool each)
{
	uint8_t p[3 + 243];
	static uint8_t got[260];
	uint32_t segment = 0;

	for (uint32_t sent = 0; sent < size; segment++) {
		uint32_t n = size - sent < 243 ? size - sent : 243;
		bool last = sent + n == size;

		p[0] = 0x06;
		p[1] = 0x00;
		p[2] = (uint8_t)n;
		memcpy(p + 3, data + sent, n);
		if (each || last) {
			uint32_t g = peri_command(PERI_EDL, p, n + 3, got, sizeof(got), 2000);

			if (g < 10 || got[9] != 0) {
				hakios_say("bt-uart: PERI %s: segment %u (at %u of %u) not taken\n", name, segment, sent, size);
				peri_say("its answer", got, g);
				return false;
			}
		} else {
			(void)peri_command(PERI_EDL, p, n + 3, NULL, 0, 0);
		}
		sent += n;
	}
	hakios_say("bt-uart: PERI %s: %u bytes in %u segments, taken\n", name, size, segment);
	return true;
}

static void peri_wake(void);

/* The whole of it; true when the core answers its version after its reset (then peri_loaded) */
static bool
peri_start(uint32_t how)
{
	static const uint8_t version[] = { 0x05, 0x00 }, arbitration[] = { 0x08, 0x00 }, reset[] = { 0x03, 0x00 };
	const char *directory = W->firmware != NULL ? W->firmware : "fw";
	uint64_t size = 0, nsize = 0;
	const uint8_t *fw = hakios_image_file(directory, "gngperifw20.tlv", &size, NULL);
	const uint8_t *nv = hakios_image_file(directory, "gngperinv20.bin", &nsize, NULL);
	static uint8_t got[260], pn[2048];
	uint32_t g, at = 0, idx, end, length, woke = 0;
	uint64_t quiet, ceiling;
	uint8_t byte;

	if (fw == NULL || size < 32 || size > 0x100000 || nv == NULL || nsize < 8 || nsize > sizeof(pn)) {
		hakios_say("bt-uart: PERI: no /%s/gngperifw20.tlv and gngperinv20.bin in the RAM disks: the core runs its ROM (the Wi-Fi "
		    "half's firmware then stops at its first vdev command, as every 16.5 run without them)\n", directory);
		return false;
	}
	g = peri_command(PERI_EDL, version, sizeof(version), got, sizeof(got), 300);
	peri_say("version before", got, g);
	if (g < 14) {
		return false;
	}
	g = peri_command(PERI_EDL, arbitration, sizeof(arbitration), got, sizeof(got), 300);
	peri_say("arbitration", got, g);
	if (!peri_send_file("gngperifw20.tlv", fw, (uint32_t)size, fw[14] == 0)) {
		return false;
	}
	g = peri_command(PERI_EDL, version, sizeof(version), got, sizeof(got), 300);
	peri_say("version after the patch", got, g);
	memcpy(pn, nv, (size_t)nsize);
	length = pn[1] | (uint32_t)pn[2] << 8 | (uint32_t)pn[3] << 16;
	if (pn[0] == 4) {
		at = 4;
		length = pn[5] | (uint32_t)pn[6] << 8 | (uint32_t)pn[7] << 16;
	}
	if (pn[at] == 2) {
		idx = at + 4;
		end = at + 4 + length < (uint32_t)nsize ? at + 4 + length : (uint32_t)nsize;
		while (idx + 12 <= end) {
			uint32_t tag = pn[idx] | (uint32_t)pn[idx + 1] << 8, tag_len = pn[idx + 2] | (uint32_t)pn[idx + 3] << 8;

			if (idx + 12 + tag_len > end) {
				break;
			}
			if (tag == 17 && tag_len >= 3) {
				hakios_say("bt-uart: PERI NVM tag 17: %02x %02x %02x (in-band sleep %s, 115200 baud)\n", pn[idx + 12],
				    pn[idx + 13], pn[idx + 14], (how & 4) ? "as the file has it" : "off");
				if (!(how & 4)) {
					pn[idx + 12] &= (uint8_t)~0x80;
				}
				pn[idx + 13] = 0;
			} else if (tag == 27 && tag_len >= 1) {
				hakios_say("bt-uart: PERI NVM tag 27: %02x (deep sleep %s)\n", pn[idx + 12],
				    (how & 2) ? "as the file has it" : "off");
				if (!(how & 2)) {
					pn[idx + 12] &= (uint8_t)~0x01;
				}
			}
			idx += 12 + tag_len;
		}
	}
	if (!peri_send_file("gngperinv20.bin", pn, (uint32_t)nsize, true)) {
		return false;
	}
	g = peri_command(PERI_GENERIC, reset, sizeof(reset), got, sizeof(got), 2000);
	peri_say("reset", got, g);
	/* it comes back asking in-band sleep's leave to send, perhaps: answered until it is quiet for 300 ms (5 s at most) */
	quiet = now_us() + 300000;
	ceiling = now_us() + 5000000;
	while (now_us() < quiet && now_us() < ceiling) {
		if (receive_byte(&byte, now_us() + 2000)) {
			if (byte == 0xfd) {
				static const uint8_t leave = 0xfc;

				(void)transmit(&leave, 1);
				woke++;
			}
			quiet = now_us() + 300000;
		}
	}
	/*
	 * (r5-wifi, 2026-11-25) asked woken, as 16.5's peri_early() did (peri_ibs = true before "PERI version after the reset": 0xfd,
	 * the chip's 0xfc within 200 ms, then the command; answered 15 ms later in the 16.5 logs): after its reset the PERI core
	 * does in-band sleep whatever its NVM says (16.5), and a command sent to it asleep may go unanswered -- which would leave
	 * peri_loaded false, and then no wake before the HCI_Reset either. A chip that is awake answers the wake at once.
	 */
	peri_loaded = true;
	peri_wake();
	g = peri_command(PERI_EDL, version, sizeof(version), got, sizeof(got), 1000);
	peri_say("version after the reset", got, g);
	peri_loaded = g >= 18;
	hakios_say("bt-uart: PERI: %s (%u wake requests answered)\n", peri_loaded ? "PATCHED AND RUNNING" : "NO ANSWER after its reset", woke);
	return peri_loaded;
}

/* In-band sleep's leave asked before a command, as 16.5 did after the PERI reset (answered 0xfc, or not at all): 200 ms */
static void
peri_wake(void)
{
	static const uint8_t wake = 0xfd, leave = 0xfc;
	uint64_t until = now_us() + 200000;
	uint8_t byte;

	if (!peri_loaded || !transmit(&wake, 1)) {
		return;
	}
	while (receive_byte(&byte, until)) {
		if (byte == 0xfc) {
			return;
		}
		if (byte == 0xfd) {
			(void)transmit(&leave, 1);
		}
	}
}

/* Shared rollback: locks and sleeping are bypassed only at loader return. */
static void
bt_cleanup(void)
{
	if (enable_changed) {
		(void)pmic_write(0x44, 0);
		enable_changed = false;
		hakios_say("bt-uart: BT_EN low at quiesce\n");
	}
	if (wlan_changed) {
		wr(GPIO_IO(W->wlan_en), saved_wlan_en[1]);
		wr(GPIO_CFG(W->wlan_en), saved_wlan_en[0]);
		wlan_changed = false;
		hakios_say("bt-uart: WLAN_EN (TLMM %u) as it was found\n", W->wlan_en);
	}
	if (uart_changed) {
		wr(SE(0x604), 2);            /* abort M and S commands; bounded acknowledgement wait */
		wr(SE(0x634), 2);
		if (!wait_clear(SE(0x40), 0x1001, 1000)) {
			hakios_say("bt-uart: UART abort timed out at cleanup\n");
		}
		wr(SE(0x614), 0);
		wr(SE(0x644), 0);
		wr(SE(0xe1c), 0);
		wr(SE(0x48), 0);
		wr(SE(0x4c), 0);
		uart_changed = false;
	}
	if (rcg_changed) {
		for (unsigned i = 1; i < 5; i++) {
			wr(RCG(4 * i), saved_rcg[i]);
		}
		wr(RCG(0), saved_rcg[0] | 1);
		if (!wait_clear(RCG(0), 1, 500)) {
			hakios_say("bt-uart: RCG restore timed out at cleanup\n");
		}
		rcg_changed = false;
	}
	if (pins_changed) {
		for (unsigned i = 0; i < 5; i++) {
			wr(GPIO_CFG(i == 4 ? W->sw_ctrl : W->uart_pins[i]), saved_pins[i]);
		}
		pins_changed = false;
	}
	if (added_votes) {
		hakios_say("bt-uart: dropping GCC votes %#x\n", added_votes);
		wr(VOTE, rd(VOTE) & ~added_votes);
		added_votes = 0;
	}
	/*
	 * The supplies and the RF clock stay voted on. They are the Wi-Fi half's too, and S7F is the parent of the UFS's VCCQ
	 * (popsicle's tree: ufshc@1d84000 qcom,vccq-parent-supply): the application processor has one vote for each, the boot
	 * loader's among it, and taking it away could cut the storage /private/var is on. (The 16.5 port never took one away.)
	 */
	if (rf_added || rails_added) {
		hakios_say("bt-uart: the supplies and the RF clock stay on (shared with Wi-Fi and the UFS)\n");
		rf_added = false;
		rails_added = 0;
	}
}

/* ---- bt=2: the controller, once it has answered, Darwin's (board/bt_host.c carries the packets) ------------- */

/*
 * Once a packet has gone out in part, the controller takes what comes next for the rest of it: its framing is lost, and
 * nothing more is sent to it (Bluetooth stops until a restart) rather than commands it would read wrong.
 */
static bool tx_lost;

static int
controller_send(const uint8_t *h4, unsigned length)
{
	if (tx_lost) {
		return EIO;
	}
	if (peri_loaded && asleep) {
		peri_wake();
		asleep = false;
	}
	if (!transmit(h4, length)) {
		tx_lost = true;
		hakios_say("bt-uart: a packet of %u bytes went out in part, or not at all: the controller is out of step with "
		    "what would follow, and is sent nothing more\n", length);
		return EIO;
	}
	return 0;
}

/*
 * Out of step with the controller: what is left of the FIFO's word and what comes until the line has been quiet for
 * 5 ms is thrown away, so that the next byte read is, as like as not, the start of a packet -- for 50 ms at most: a
 * controller that does not pause (a scan's reports back to back) would otherwise keep bluetoothd's packets waiting for
 * seconds, and the next look tries again. -1.
 */
static int
out_of_step(void)
{
	unsigned dropped = rx_left;
	uint64_t until = now_us() + 50000;
	uint8_t byte;

	rx_left = 0;
	while (dropped < 65536 && now_us() < until && receive_byte(&byte, now_us() + 5000 < until ? now_us() + 5000 : until)) {
		dropped++;
	}
	hakios_say("bt-uart: %u more bytes thrown away to be in step again\n", dropped);
	return -1;
}

/* A whole H4 packet from the controller: its type within WAIT_MS, the rest within 200 ms of it; -1: out of step */
static int
controller_receive(uint8_t *h4, unsigned room, unsigned wait_ms)
{
	uint64_t deadline = now_us() + wait_ms * 1000ull;
	unsigned have = 0, length = 0, header;

	do {
		if (room < 5 || !receive_byte(&h4[0], deadline)) {
			return 0;
		}
	} while (in_band_sleep(h4[0]));
	have = 1;
	if (h4[0] == 0x34) {            /* (the PERI core's event: host, code, length) passed over */
		uint8_t rest[3], byte;

		deadline = now_us() + 200000;
		for (unsigned i = 0; i < 3; i++) {
			if (!receive_byte(&rest[i], deadline)) {
				return 0;
			}
		}
		for (unsigned left = rest[2]; left != 0 && receive_byte(&byte, deadline); left--) {
		}
		passed_packets++;
		return 0;
	}
	/* (what a controller sends: ACL 2, SCO 3, an event 4, ISO 5; its header has the length) */
	header = h4[0] == BT_H4_EVENT ? 3 : h4[0] == BT_H4_SCO ? 4 : h4[0] == BT_H4_ACL || h4[0] == BT_H4_ISO ? 5 : 0;
	if (header == 0) {
		hakios_say("bt-uart: a byte %#x from the controller where a packet was to begin: out of step\n", h4[0]);
		return out_of_step();
	}
	deadline = now_us() + 200000;
	while (have < header || have < (length = bt_h4_length(h4, have))) {
		if (length > room) {
			hakios_say("bt-uart: a packet of %u bytes from the controller, room for %u: out of step\n", length, room);
			return out_of_step();
		}
		if (!receive_byte(&h4[have], deadline)) {
			hakios_say("bt-uart: a packet from the controller cut short after %u bytes\n", have);
			return out_of_step();
		}
		have++;
	}
	/* (the controller's own log, should it come after all: ACL on a handle bluetoothd never opened) */
	if (h4[0] == BT_H4_ACL && ((h4[1] | h4[2] << 8) & 0xfff) == 0xedc) {
		passed_packets++;
		return 0;
	}
	return (int)have;
}

static const struct board_bt_controller qualcomm_uart = {
	.name = "the Qualcomm controller on the UART", .send = controller_send, .receive = controller_receive,
};

void
hakios_bt_uart_quiesce(void)
{
	returning = true;
	bt_cleanup();
	returning = false;
}

static void
bt_thread(__unused void *arg, __unused wait_result_t result)
{
	const struct hakios_board *b = hakios_board();
	int mode = 0, fw = 1, attempt = 0;
	uint32_t peri = 0, wifi = 0;
	static const uint8_t reset[] = { 1, 3, 0x0c, 0 };
	static const uint8_t getver[] = { 1, 0, 0xfc, 1, 0x19 };

	PE_parse_boot_argn("bt", &mode, sizeof(mode));
	/* bt_fw=0: at bt=2, the controller handed over as its ROM runs, without the firmware bluetooth { } names */
	PE_parse_boot_argn("bt_fw", &fw, sizeof(fw));
	/* bt_peri=N: the chip's PERI core patched before anything else (peri_start); the Wi-Fi half needs it, Bluetooth does not */
	PE_parse_boot_argn("nw", &wifi, sizeof(wifi));
	peri = wifi != 0;
	PE_parse_boot_argn("bt_peri", &peri, sizeof(peri));
	se = ml_io_map(W->serial_engine, 0x4000);
	wrapper = ml_io_map(W->wrapper, 0x1000);
	gcc = ml_io_map(b->clocks.gcc, BT_GCC_WINDOW);
	tlmm = ml_io_map(b->pins.tlmm, TLMM_SIZE);
	db = ml_io_map_wcomb(b->rpmh.cmd_db, b->rpmh.cmd_db_size);
	rsc_base = ml_io_map(b->rpmh.rsc, 0x10000);
	if (!se || !wrapper || !gcc || !tlmm || !db || !rsc_base) {
		hakios_say("bt-uart: mapping failed\n");
		goto done;
	}
	if (!inspect() || mode == -1) {
		goto done;
	}
	/* The engine first, and its own loopback while the controller is still off (the 16.5 port's steps 1 and 2): what it sends
	 * itself is not to reach a controller that would take it for the start of a packet. Then the power, the pins, BT_EN. */
 retry:  /* (popsicle 2026-11-30) the controller sometimes does not wake on a boot (all-00s MAC, no HCI_Reset answer); power-cycle and try again */
	if (!clocks_on() || (!engine_looked_at && !engine_ready()) || !uart_init(16, true)) {
		goto failed;
	}
	uart_loopback();
	if (!power_on()) {
		goto failed;
	}
	if ((peri & 1) != 0) {
		(void)peri_start(peri);
		uart_stop_rx();
		if (!uart_init(16, true)) {
			goto failed;
		}
	}
	/* The engine's oversampling (16 from QUP 2.5, 32 before) and the controller's CTS are what the first
	 * answer depends on; each way is tried in turn. */
	{
		static const struct { unsigned sampling; bool flow; } ways[] = { { 16, true }, { 16, false }, { 32, true }, { 32, false } };
		bool answered = false;

		hakios_say("bt-uart: QUP HW version %#x\n", rd(wrapper + 4));
		for (unsigned w = 0; w < sizeof(ways) / sizeof(ways[0]) && !answered; w++) {
			if (w > 0) {            /* (the first way is how power_on() left it) */
				uart_stop_rx();
				if (!uart_init(ways[w].sampling, ways[w].flow)) {
					goto failed;
				}
			}
			uart_state("after setup");
			hakios_say("bt-uart: sending HCI_Reset\n");
			peri_wake();
			answered = transmit(reset, sizeof(reset)) && wait_event(false, 500);
			uart_state(answered ? "answered" : "no answer");
		}
		if (!answered) {
			goto failed;
		}
	}
	hakios_say("bt-uart: sending Qualcomm EDL_PATCH_GETVER\n");
	peri_wake();
	if (!transmit(getver, sizeof(getver)) || !wait_event(true, 500)) {
		goto failed;
	}
	if (mode == 2 && W->rampatch != NULL && fw) {
		if (!firmware()) {
			hakios_say("bt-uart: the firmware was not taken\n");
			goto failed;
		}
		if (!transmit(getver, sizeof(getver)) || !wait_event(true, 1000)) {
			hakios_say("bt-uart: no version from the patched controller\n");
		}
		hakios_say("bt-uart: identification complete; the firmware taken (%u packets of the controller's own passed over)\n",
		    passed_packets);
	} else {
		hakios_say("bt-uart: identification complete; no firmware downloaded%s\n", mode != 2 ? "" : W->rampatch == NULL ?
		    " (bluetooth { } names none: the controller runs its ROM)" : " (bt_fw=0)");
	}
	if (mode == 2) {
		uint8_t address[6];
		int error;

		/* the service's address is the controller's own (its link keys and pairings are made with it), not the loader's */
		if (controller_address(address) &&
		    (address[0] | address[1] | address[2] | address[3] | address[4] | address[5]) != 0) {
			board_bt_set_address(address);
		} else {
			/* (popsicle 2026-11-30) the controller sometimes reports its address as all-00s even though it
			 * attached; do NOT overwrite the loader's valid MAC with zeros -- marconi-bt rejects all-00s */
			hakios_say("bt-uart: the controller's address not read or all-00s: the loader's valid MAC is kept\n");
		}
		rx_poll_us = 1000;      /* (inside a packet; between packets board/bt_host.c waits, and looks with no wait at all) */
		error = board_bt_start(&qualcomm_uart);

		if (error != 0) {
			hakios_say("bt-uart: not handed to Darwin (%d)\n", error);
			goto failed;
		}
		hakios_say("bt-uart: the controller is Darwin's from here on\n");
	}
	goto done;
 failed:
	bt_cleanup();
	if (++attempt < 4) {
		hakios_say("bt-uart: bring-up failed (attempt %d); power-cycled, retrying\n", attempt);
		goto retry;
	}
	hakios_say("bt-uart: bring-up stopped after %d attempts; powering down\n", attempt);
 done:
	bringing_up = false;
	hakios_say("bt-uart: done\n");
	thread_terminate(current_thread());
}

void
hakios_bt_uart_init(void)
{
	int mode = 0;
	thread_t thread;

	/* boot-arg bt=-1: read and log only; bt=1: power, UART and HCI identification; bt=2: then the controller
	 * Darwin's (bluetoothd's); bt=0/absent: off. */
	if (!PE_parse_boot_argn("bt", &mode, sizeof(mode)) || (mode != -1 && mode != 1 && mode != 2)) {
		return;
	}
	if (!hakios_board_has(HAKIOS_HAS_BLUETOOTH_WCN_UART)) {
		hakios_say("bt-uart: board.dts lists no \"bluetooth-wcn-uart\" feature\n");
		return;
	}
	const struct hakios_board *b = hakios_board();

	if (!W->serial_engine || !W->wrapper || !W->supply_count || W->supply_count > 8 || !W->rf_clock ||
	    !b->clocks.gcc || !b->pins.tlmm || !b->rpmh.rsc || !b->rpmh.cmd_db || !b->spmi.channels ||
	    (W->enable_bus == 1 && !b->spmi.cnfg_bus1)) {
		hakios_say("bt-uart: incomplete bluetooth { }, clocks { }, pins { }, rpmh { } or spmi { }\n");
		return;
	}
	bringing_up = true;
	if (kernel_thread_start(bt_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	} else {
		bringing_up = false;
	}
}
