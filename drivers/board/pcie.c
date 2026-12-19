/*
 * pcie.c (popsicle, 12377, 2026-11-24): our iOS 16.5 bsd/dev/hakios.pcie.c on upstream's 12377 kernel, made by
 * Desktop/XiaomiOS/work/port-wifi27.py. Board feature "wifi-peach" (board/nw.c starts it: nw=1, or peach=1 / pcie=N).
 * Edit the script, not this file.
 */
/*
 * The first PCIe controller of the Xiaomi 17 Pro Max (popsicle, SM8850), and the Wi-Fi radio behind it (Qualcomm's
 * "peach", PCI 17cb:110e): the radio powered and the link brought up, one step at a time, with boot-arg pcie=N --
 * the steps 1 to N, each said in the log before it is made and waited after (pcie_pause=MS, default 1500), so that a
 * phone that does not survive one shows on its screen which. Every address below is this phone's. Nothing here
 * touches storage.
 *
 *   1  reads   the clock controller's view of PCIe 0 (power domains, clocks, resets), the radio's pins, and the
 *              command database's addresses of the radio's supplies and reference clock
 *   2  writes  the radio on: its seven supplies and its reference clock asked of RPMh, its enable pin high
 *   3  writes  PCIe 0's two power domains on
 *   4  writes  PCIe 0's clocks set up and on (all but the PHY's pipe clock), the controller and PHY reset
 *   5  writes  the PHY set up (its device tree's sequence), its pipe clock on, and waits for it to be ready
 *   6  writes  the controller in root complex mode, the radio out of reset, link training; waits for the link
 *   7  reads   the radio's configuration space through the controller: its vendor and device
 *   8  writes  the radio's registers (BAR0) placed in the controller's memory window, memory and bus mastering on;
 *              reads the start of its MHI registers through it
 *   9  writes  an SMMU bank for the radio's DMA, and the first 512 KB of its firmware (fw/amss20.bin of a RAM
 *              disk) given to its boot ROM through BHI: the boot loader (SBL) starts if all is well
 *
 * The way is Qualcomm's own driver's (msm_pcie_enable() of pci-msm.c, Xiaomi's kernel source for this phone, read
 * for the order and the registers, not built), without its "CESTA" state machine: that driver's own branch for
 * platforms where CESTA is not enabled routes the clock request back to the controller, and the clocks are then
 * switched as on the SoCs before. The link is asked for at Gen 1, the least it can be.
 *
 * Addresses: the device tree (pcie@1c00000: parf 0x1c00000, phy 0x1c06000, dm_core 0x4_00000000, elbi
 * 0x4_00000f20, iatu 0x4_10000000; perst gpio 102; qcom,cnss-peach: wlan-en gpio 16, sw-ctrl gpios 18 and 19, the
 * supplies), Linux's drivers/clk/qcom/gcc-kaanapali.c for the clock controller, and bsd/dev/hakios.synaptics.c for
 * the pins and RPMh (whose register layouts are repeated here).
 */
#include <kern/clock.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <mach/vm_param.h>
#include <pexpert/pexpert.h>
#include <sys/board/input.h>
#include <sys/errno.h>
#include <sys/systm.h>
#include <vm/vm_kern.h>
#include <vm/vm_kern_xnu.h>          /* (12377: kmem_alloc, KMA_*) */

#include "cache.h"
#include "kernel.h"          /* (ml_io_map_unmappable, kvtophys: as XNU defines them) */
#include "log.h"

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);

/*
 * (12377) What 16.5 had in other files:
 *  - every boot-arg through board/nw.c's hakios_nw_bootarg(): nw=1 stands for the set start-ios.ps1 -WiFi gave
 *    (pcie_bten=2 pcie_wcal=1 peach=1 peach_wait=30 ...), each still overridden by its own boot-arg
 *  - DC CIVAC by lines (16.5's hakios.mhi.c): drivers/board/cache.h
 *  - the PMIC's GPIOs (16.5's hakios.buttons.c: BT_EN with pcie_bten=0/1, the chip's sleep clock with pmic_sleepclk=2)
 *    are not in 12377's buttons.c: weak stand-ins that say no; a driver that brings them back replaces these
 *  - the radio's MHI test without the runtime (pcie=10, 16.5's hakios.mhi.c): not here; a weak stand-in
 */
#define PE_parse_boot_argn(name, value, size) hakios_nw_bootarg((name), (value), (int)(size))
bool hakios_nw_bootarg(const char *name, void *value, int size);
int hakios_nw_start(void);              /* board/nw.c: the Wi-Fi runtime brought up, and run (does not return while it runs) */

/* what this file gives the others (16.5 declared them in sys/hakios.input.h): board/nw.c, and Bluetooth's half */
const char *hakios_pcie_aspm_text(void);
void hakios_pcie_gpio_set(unsigned pin, bool high);
int hakios_pcie_gpio_get(unsigned pin);
uint32_t hakios_pcie_gpio_cfg(unsigned pin);
void hakios_pcie_gpio_input_pullup(unsigned pin);
bool hakios_pcie_chip_supplies_on(void);
uint64_t hakios_pcie_dma_map(vm_offset_t va, uint64_t size);
uint64_t hakios_pcie_dma_translate(uint64_t iova);
void hakios_pcie_dma_faults(uint32_t *fsr, uint64_t *far);
bool hakios_pcie_radio_start(void);
bool hakios_pcie_radio_cycle(void);
bool hakios_pcie_link_ready(void);
bool hakios_pcie_pm_words(uint32_t w[9]);
bool hakios_pcie_link_words(uint32_t *elbi_status, uint32_t *link_control_status);
void hakios_pcie_bar0(uint64_t *physical, uint64_t *size);
uint32_t hakios_pcie_config_read(uint32_t offset, uint32_t size);
void hakios_pcie_config_write(uint32_t offset, uint32_t size, uint32_t value);
uint32_t hakios_pcie_radio_read(uint32_t offset);
void hakios_pcie_radio_read_block(uint32_t offset, uint32_t *out, uint32_t count);
void hakios_pcie_msi_on(void);
void hakios_pcie_init(void);
void hakios_peach_quiesce(void);        /* arch/arm64/kernel/loader_return.c */

static inline void
hakios_dcache_to_memory(const void *va, unsigned long long size)
{
	hakios_cache_flush((uintptr_t)va, (uintptr_t)va + (uintptr_t)size);
}

int hakios_pmic_gpio_set(uint32_t spmi_bus, uint32_t slave, uint32_t gpio_base, uint32_t gpio, int level, int *was);
int hakios_pmic_gpio_func(uint32_t spmi_bus, uint32_t slave, uint32_t gpio_base, uint32_t gpio, uint32_t function_index, int configure);
int lx_os_mhi_power_up(const char *firmware, unsigned long sbl_size, unsigned long seg_len);

__attribute__((weak)) int
hakios_pmic_gpio_set(__unused uint32_t spmi_bus, __unused uint32_t slave, __unused uint32_t gpio_base, __unused uint32_t gpio,
    __unused int level, int *was)
{
	if (was != NULL) {
		*was = -1;
	}
	hakios_say("pcie: (no PMIC GPIO driver in this kernel: the pin is left as it is)\n");
	return -1;
}

__attribute__((weak)) int
hakios_pmic_gpio_func(__unused uint32_t spmi_bus, __unused uint32_t slave, __unused uint32_t gpio_base, __unused uint32_t gpio,
    __unused uint32_t function_index, __unused int configure)
{
	return -1;
}

__attribute__((weak)) int
lx_os_mhi_power_up(__unused const char *firmware, __unused unsigned long sbl_size, __unused unsigned long seg_len)
{
	hakios_say("pcie: the MHI test of pcie=10 (16.5's hakios.mhi.c) is not in this kernel: nw=1 runs the runtime instead\n");
	return ENXIO;
}

static vm_offset_t gcc, tlmm, rsc, cmd_db, parf, phy, dbi, elbi, iatu;
static vm_offset_t endpoint;    /* the radio's configuration space, once step 7 has mapped it */

/* the "pcie: aspm" lines, kept for hakios.nw.c's log (work/wifi-scripts/add-aspm-readout.py, 2026-11-12) */
static char aspm_text[4096];
static uint32_t aspm_len;
static void aspm_say(const char *format, ...) __printflike(1, 2);
static void
aspm_say(const char *format, ...)
{
	char line[320];
	va_list list;
	int k;

	va_start(list, format);
	k = vsnprintf(line, sizeof(line), format, list);
	va_end(list);
	hakios_say("%s", line);
	if (k > 0 && aspm_len + (uint32_t)k < sizeof(aspm_text)) {
		memcpy(aspm_text + aspm_len, line, (size_t)k + 1);
		aspm_len += (uint32_t)k;
	}
}
const char *hakios_pcie_aspm_text(void);
const char *
hakios_pcie_aspm_text(void)
{
	return aspm_text;
}
static vm_offset_t mhi;         /* the radio's MHI registers (BAR0), once step 8 has mapped them */
static uint64_t bar0_phys;      /* ... and where BAR0 was placed, and its size */
static uint32_t bar0_size;
static uint32_t pause_ms = 1500;
static bool radio_cycling;      /* hakios_pcie_radio_cycle is at work: step_radio_on then cuts the supplies as well */

/*
 * One plain load or store per register access, as Linux's readl()/writel() make sure: the apps SMMU is the
 * hypervisor's to emulate, which decodes a trapped access from its syndrome, and an access with write-back
 * addressing has none -- the compiler's "ldr w13, [x12], #4" over the stream match registers came back as an
 * external abort (2026-10-30), where a plain ldr of the same register is answered.
 */
static inline uint32_t
rd(vm_offset_t address)
{
	uint32_t value;

	__asm__ volatile ("ldr %w0, [%1]" : "=r" (value) : "r" (address) : "memory");
	return value;
}

static inline void
wr(vm_offset_t address, uint32_t value)
{
	__asm__ volatile ("str %w0, [%1]" : : "rZ" (value), "r" (address) : "memory");
	__asm__ volatile ("dsb sy" ::: "memory");
}

static void
sleep_us(uint32_t us)
{
	delay_for_interval(us, NSEC_PER_USEC);
}

static void
sleep_ms(uint32_t ms)
{
	delay_for_interval(ms, NSEC_PER_MSEC);
}

/* a step: said, then waited for, so that what comes next is on the screen before it is made */
static void
announce(unsigned n, const char *what)
{
	hakios_say("pcie: step %u: %s\n", n, what);
	sleep_ms(pause_ms);
}

/*
 * A look at the apps SMMU's first stream match register, announced first: in step 9 that read ended in an
 * external abort (2026-10-30) where the touch screen's driver reads it every run. Boot-arg pcie_smmu_probe=1 makes
 * this look after steps 1, 6 and 8 to find which step changes that.
 */
static uint32_t smmu_probe;
static uint32_t smmu_wait_ms = 500;     /* pcie_smmu_wait=MS: the pause before step 9's SMMU accesses */

static void
smmu_look(const char *when)
{
	vm_offset_t smmu;

	if (!smmu_probe) {
		return;
	}
	hakios_say("pcie: next: the SMMU's first stream match register, %s\n", when);
	sleep_ms(300);
	smmu = ml_io_map(0x15000000UL, 0x2000);
	hakios_say("pcie: SMMU %s: ID %#x, SMR0 %#x\n", when, rd(smmu + 0x20), rd(smmu + 0x800));
}

/* ---- pins (TLMM_REG, as in hakios.synaptics.c) -------------------------------------------------------- */

#define TLMM_PHYS               0x0f100000UL
#define TLMM_SIZE               0x100000UL
#define GPIO_CFG(n)             (tlmm + 0x1000UL * (n))         /* [1:0] pull, [5:2] function, [8:6] drive, [9] output */
#define GPIO_IO(n)              (tlmm + 0x1000UL * (n) + 4)     /* bit 0 in, bit 1 out */
#define GPIO_EGPIO_PRESENT      (1u << 11)
#define GPIO_EGPIO_ENABLE       (1u << 12)
#define PIN_WLAN_EN             16
#define PIN_SW_CTRL             18
#define PIN_SW_CTRL_WL_CX       19
#define PIN_PERST               102
#define PIN_CLKREQ              103
#define PIN_WAKE                104

static void
gpio_output(unsigned pin, bool high)
{
	uint32_t egpio = (rd(GPIO_CFG(pin)) & GPIO_EGPIO_PRESENT) ? GPIO_EGPIO_ENABLE : 0;

	wr(GPIO_IO(pin), high ? 2 : 0);         /* the level first, so that the pin never drives the wrong one */
	wr(GPIO_CFG(pin), 0 | 0 << 2 | 0 << 6 | 1u << 9 | egpio);
}

/* for hakios.nw.c: the radio's sideband lines (SOL) */
void
hakios_pcie_gpio_set(unsigned pin, bool high)
{
	gpio_output(pin, high);
}

int
hakios_pcie_gpio_get(unsigned pin)
{
	return (int)(rd(GPIO_IO(pin)) & 1);
}

/* for hakios.nw.c's pin watch (2026-11-10): a pin's configuration word, and a pin made an input with its pull-up
 * (the PCIe WAKE# line, open drain from the chip, as Android's pcie0_wake_default pinctrl: gpio function, pull-up) */
uint32_t
hakios_pcie_gpio_cfg(unsigned pin)
{
	return rd(GPIO_CFG(pin));
}

void
hakios_pcie_gpio_input_pullup(unsigned pin)
{
	uint32_t keep = rd(GPIO_CFG(pin)) & (GPIO_EGPIO_PRESENT | GPIO_EGPIO_ENABLE);

	wr(GPIO_CFG(pin), keep | 3u | 0 << 2 | 0 << 6);
}

static void
show_pin(const char *name, unsigned pin)
{
	hakios_say("pcie:   pin %s (gpio %u): configuration %#x, level %u\n", name, pin, rd(GPIO_CFG(pin)), rd(GPIO_IO(pin)) & 1);
}

/* ---- RPMh: the command database and one sequencer slot (as in hakios.synaptics.c, version 3 layout) ------ */

#define CMD_DB_PHYS             0x81c60000UL
#define CMD_DB_SIZE             0x20000UL
#define RSC_PHYS                0x18920000UL    /* apps_rsc drv-2 */
#define RSC_SIZE                0x10000UL
#define TCS(reg)                (rsc + 0xd00 + (reg))
#define TCS_IRQ_ENABLE          0x00
#define TCS_IRQ_STATUS          0x04
#define TCS_IRQ_CLEAR           0x08
#define TCS_WAIT_FOR_COMPLETION 0x20
#define TCS_CONTROL             0x24
#define TCS_CONTROL_ENABLE      (1u << 16)
#define TCS_CONTROL_TRIGGER     (1u << 24)
#define TCS_STATUS              0x28
#define TCS_CMD_ENABLE          0x2c
#define TCS_CMD_MSGID(n)        (0x34 + 24 * (n))
#define TCS_CMD_ADDR(n)         (0x38 + 24 * (n))
#define TCS_CMD_DATA(n)         (0x3c + 24 * (n))
#define MSGID_WRITE_4_BYTES     0x10008
#define MSGID_RESPONSE          0x100
#define VRM_VOLTAGE             0
#define VRM_ENABLE              4
#define VRM_MODE                8
#define VRM_MODE_LDO_HPM        7

struct cmd_db_slave {
	uint16_t id, header_offset, data_offset, count, version, reserved[3];
};
struct cmd_db_header {
	uint32_t version;
	uint8_t magic[4];
	struct cmd_db_slave slave[8];
	uint32_t checksum, reserved;
	uint8_t data[];
};
struct cmd_db_entry {
	char id[8];
	uint32_t priority[2];
	uint32_t address;
	uint16_t length, offset;
};

/*
 * boot-arg dada=1: the Wi-Fi radio brought up as the port at github.com/superboyyy/hakios-arm64e-dada does (its link_up()/rails()),
 * the same chip on another phone: the SMPS rails left in the mode they are in (not PWM: with it their firmware died at its first
 * radio work), the shared antenna's LDO not voted, the memory path's votes theirs (SN4/SH0/MC0 0x1000, ACV on), WLAN_EN held low
 * 150 ms then high with 100 ms after.
 */
static bool
dada(void)
{
	static int known = -1;
	uint32_t on = 0;

	if (known < 0) {
		known = PE_parse_boot_argn("dada", &on, sizeof(on)) && on != 0;
	}
	return known != 0;
}

static uint32_t
rpmh_address(const char *name)
{
	const struct cmd_db_header *db = (const struct cmd_db_header *)cmd_db;
	char id[8] = { 0 };

	if (db->magic[0] != 0xdb || db->magic[1] != 0x30 || db->magic[2] != 0x03 || db->magic[3] != 0x0c) {
		return 0;
	}
	/* all 8 bytes: a name of 8 ("vrm.wcal") has no terminator in the database, and strlcpy would keep 7 */
	strncpy(id, name, sizeof(id));
	for (unsigned s = 0; s < 8; s++) {
		const struct cmd_db_slave *slave = &db->slave[s];
		const struct cmd_db_entry *entry = (const struct cmd_db_entry *)(db->data + slave->header_offset);

		if (slave->id == 0 || slave->header_offset >= CMD_DB_SIZE - 0x1000 || slave->count > 512) {
			continue;
		}
		for (unsigned i = 0; i < slave->count; i++) {
			if (memcmp(entry[i].id, id, sizeof(id)) == 0) {
				return entry[i].address;
			}
		}
	}
	return 0;
}

/* every entry of the command database whose name begins so (to find the reference clock's) */
static void
rpmh_list(const char *prefix)
{
	const struct cmd_db_header *db = (const struct cmd_db_header *)cmd_db;
	size_t n = strlen(prefix);

	for (unsigned s = 0; s < 8; s++) {
		const struct cmd_db_slave *slave = &db->slave[s];
		const struct cmd_db_entry *entry = (const struct cmd_db_entry *)(db->data + slave->header_offset);

		if (slave->id == 0 || slave->header_offset >= CMD_DB_SIZE - 0x1000 || slave->count > 512) {
			continue;
		}
		for (unsigned i = 0; i < slave->count; i++) {
			if (strncmp(entry[i].id, prefix, n) == 0) {
				hakios_say("pcie:   command database: %.8s at %#x\n", entry[i].id, entry[i].address);
			}
		}
	}
}

static bool rpmh_write_unlocked(const uint32_t *address, const uint32_t *data, unsigned count);

/* (12377) the slot set is one for all its users (drivers/board/rpmh.h): taken around each request */
static bool
rpmh_write(const uint32_t *address, const uint32_t *data, unsigned count)
{
	bool done;

	hakios_rpmh_lock();
	done = rpmh_write_unlocked(address, data, count);
	hakios_rpmh_unlock();
	return done;
}

static bool
rpmh_write_unlocked(const uint32_t *address, const uint32_t *data, unsigned count)
{
	uint32_t irq_enable = rd(TCS(TCS_IRQ_ENABLE));
	bool done = false;

	for (int i = 0; rd(TCS(TCS_STATUS)) == 0; i++) {
		if (i > 2000) {
			hakios_say("pcie: RPMh: the command slots stay busy\n");
			return false;
		}
		sleep_us(100);
	}
	wr(TCS(TCS_CONTROL), rd(TCS(TCS_CONTROL)) & ~(TCS_CONTROL_TRIGGER | TCS_CONTROL_ENABLE));
	wr(TCS(TCS_IRQ_CLEAR), 1);
	for (unsigned i = 0; i < count; i++) {
		wr(TCS(TCS_CMD_MSGID(i)), MSGID_WRITE_4_BYTES | MSGID_RESPONSE);
		wr(TCS(TCS_CMD_ADDR(i)), address[i]);
		wr(TCS(TCS_CMD_DATA(i)), data[i]);
	}
	wr(TCS(TCS_WAIT_FOR_COMPLETION), (1u << count) - 1);
	wr(TCS(TCS_CMD_ENABLE), (1u << count) - 1);
	wr(TCS(TCS_IRQ_ENABLE), irq_enable | 1);
	wr(TCS(TCS_CONTROL), TCS_CONTROL_ENABLE);
	wr(TCS(TCS_CONTROL), TCS_CONTROL_ENABLE | TCS_CONTROL_TRIGGER);
	for (int i = 0; i < 2000 && !done; i++) {
		done = (rd(TCS(TCS_IRQ_STATUS)) & 1) != 0;
		if (!done) {
			sleep_us(100);
		}
	}
	wr(TCS(TCS_CONTROL), rd(TCS(TCS_CONTROL)) & ~(TCS_CONTROL_TRIGGER | TCS_CONTROL_ENABLE));
	wr(TCS(TCS_CMD_ENABLE), 0);
	wr(TCS(TCS_WAIT_FOR_COMPLETION), 0);
	wr(TCS(TCS_IRQ_CLEAR), 1);
	wr(TCS(TCS_IRQ_ENABLE), irq_enable);
	if (!done) {
		hakios_say("pcie: RPMh: no answer to the request\n");
	}
	return done;
}

/*
 * The radio's supplies (qcom,cnss-peach's vdd-wlan-*-supply and their regulators), in the order a chip's power
 * comes up: the always-on and I/O rails, the antenna switch's, the digital cores', the radio's front ends'. The
 * voltages are the least of each one's qcom,vdd-wlan-*-config, and the most beside it.
 *
 * boot-arg pcie_volts=1: each at the most its config allows. The radio's boot ROM reads its own fuses unreliably at
 * the least: the serial number it reports from them came out 23 ways in 40 runs, bits flipped about 0x4d03ac60
 * (2026-10-31) -- and the key hash it checks the SBL's signature against comes from the same fuses, which would refuse
 * an SBL that arrived whole (it does: every segment arrives the file's, then error 0xef0e0003). On Android the shared
 * rails carry other consumers' votes too.
 */
static const struct supply {
	const char *what, *name;
	uint32_t millivolts, max_millivolts;
	bool ldo;
} supplies[] = {
	{ "aon (pmh0110_g_l2)", "L2G_E0", 1800, 1800, true },
	{ "io12 (pmh0110_g_l3)", "L3G_E0", 1200, 1200, true },
	{ "ant-share (pmr735d_l3)", "L3K_E1", 1200, 1200, true },
	{ "cx (pmh0104_s1)", "S1J_E1", 892, 1000, false },
	{ "dig (pmh0104_s2)", "S2J_E1", 892, 1000, false },
	{ "rfa2 (pmh0110_f_s7)", "S7F_E0", 1328, 1340, false },
	{ "rfa1 (pmh0110_f_s8)", "S8F_E0", 1876, 2000, false },
};

/*
 * (12377, 2026-11-25) What a power cycle may never take away. 16.5's cold cycle (a stuck firmware's restart: about every second
 * start there) withdrew all seven rails and the reference clock for 1.5 s; there the storage was not in use. Here /private/var is
 * on the UFS, whose VCCQ's parent is S7F (the tree's ufshc@1d84000 qcom,vccq-parent-supply), and this processor has one vote for
 * each rail, the boot loader's and Bluetooth's among it: S7F and S8F (both a PMIC buck other LDOs stand on) are never voted off,
 * and with Bluetooth in the boot (bt=N) none is, nor the clock. Android's regulators count their users, so with Bluetooth on its
 * Wi-Fi restart is WLAN_EN alone as well.
 */
static bool
supply_stays(const char *name)
{
	int bt = 0;

	return strncmp(name, "S7F", 3) == 0 || strncmp(name, "S8F", 3) == 0 ||
	       (PE_parse_boot_argn("bt", &bt, sizeof(bt)) && bt != 0);
}

/* the reference clock (clocks = <&rpmhcc 6>: RF_CLK1), a "VRM" clock of RPMh: on is 1 at its address + 4 */
static const char *const rf_clock_names[] = { "rfclka1", "rfclkd1", "rfclk1" };

static bool
supply_on(const struct supply *s)
{
	uint32_t base = rpmh_address(s->name);
	uint32_t address[3] = { base + VRM_VOLTAGE, base + VRM_ENABLE, base + VRM_MODE };
	uint32_t data[3] = { s->millivolts, 1, VRM_MODE_LDO_HPM }, most = 0;
	unsigned count = 3;

	if (PE_parse_boot_argn("pcie_volts", &most, sizeof(most)) && most != 0) {
		data[0] = s->max_millivolts;
	}
	if (base == 0) {
		hakios_say("pcie: supply %s: no %s in the command database\n", s->what, s->name);
		return false;
	}
	/* the mode for every one, not only the LDOs: 7 is an LDO's high-power mode and a PMIC5 SMPS's PWM, which keeps
	 * the radio's digital rails (S1J, S2J) out of the light-load modes that cannot carry its boot ROM at work */
	if (dada() && !s->ldo) {
		count = 2;              /* (voltage and enable only: the mode left as it is) */
	}
	/*
	 * boot-arg pcie_rails=1 (2026-11-10): the rails as Android has them (logs/android-livestate.tar regulator_summary): S7F (rfa2)
	 * "fast" at 1224 mV, S8F (rfa1) 1800 mV, the SMPS S1J/S2J/S8F in the mode they are in (never forced to PWM). The firmware's
	 * processor halts at random heavy moments (start, scan, join, data: no crash, no watchdog, deaf to RDDM and SOL), and the other
	 * port of this chip found forced PWM killed its firmware at the first radio work.
	 */
	{
		static int android = -1;
		uint32_t v = 0;

		if (android < 0) {
			android = PE_parse_boot_argn("pcie_rails", &v, sizeof(v)) && v != 0;
		}
		if (android) {
			if (strcmp(s->name, "S7F_E0") == 0) {
				data[0] = 1224;
			} else if (strcmp(s->name, "S8F_E0") == 0) {
				data[0] = 1800;
			}
			if (!s->ldo && strcmp(s->name, "S7F_E0") != 0) {
				count = 2;
			}
		}
	}
	if (!rpmh_write(address, data, count)) {
		return false;
	}
	hakios_say("pcie:   supply %s on at %u mV (%s at %#x)\n", s->what, data[0], s->name, base);
	return true;
}

/* ---- the clock controller: PCIe 0 (gcc-kaanapali.c) ---------------------------------------------------- */

#define GCC_PHYS                0x00100000UL
#define GCC_SIZE                0x000b0000UL
#define GDSC_PCIE0              0x6b004         /* [0] collapse, [31] on */
#define GDSC_PCIE0_PHY          0x6c000
#define GDSC_COLLAPSE_VOTE      0x5214c         /* bit 0 the controller's, bit 2 the PHY's: set = collapsed */
#define GDSC_ON                 (1u << 31)
#define VOTE_PCIE0              0x52008         /* the branches voted on: 0 slave AXI, 1 master AXI, 2 config AHB, */
#define VOTE_PCIE0_SLV_AXI      (1u << 0)       /* 3 aux, 4 pipe, 5 slave Q2A AXI */
#define VOTE_PCIE0_MSTR_AXI     (1u << 1)
#define VOTE_PCIE0_CFG_AHB      (1u << 2)
#define VOTE_PCIE0_AUX          (1u << 3)
#define VOTE_PCIE0_PIPE         (1u << 4)
#define VOTE_PCIE0_SLV_Q2A      (1u << 5)
#define VOTE_PHY_AUX            0x52018         /* bit 31 */
#define VOTE_PHY_RCHNG          0x52000         /* bit 22 */
#define RCG_AUX                 0x6b094         /* 19.2 MHz: the crystal */
#define RCG_PHY_AUX             0x6b0ac
#define RCG_PHY_RCHNG           0x6b078         /* 100 MHz: GPLL0's even output (source 6) over 3 */
#define PIPE_MUX                0x6b090         /* 0 the PHY's pipe clock, 2 the crystal */
#define BCR_PCIE0               0x6b000
#define BCR_PCIE0_PHY           0x6c01c
#define CLOCK_OFF               (1u << 31)

/*
 * skip: the clock does not say it runs until it is used (Linux's BRANCH_HALT_SKIP: the master AXI clock read "off"
 * once on, 2026-10-30, as Linux expects; the pipe clock likewise)
 */
static const struct branch {
	const char *name;
	uint32_t halt;
	bool skip;
} branches[] = {
	{ "slave AXI", 0x6b020, false }, { "master AXI", 0x6b030, true }, { "config AHB", 0x6b040, false },
	{ "aux", 0x6b044, false }, { "slave Q2A AXI", 0x6b01c, false }, { "PHY aux", 0x6b054, false },
	{ "PHY refgen", 0x6b074, false }, { "pipe", 0x6b064, true },
};

static void
show_gcc(const char *when)
{
	hakios_say("pcie: %s: power domains: controller %#x, PHY %#x, collapse votes %#x; votes %#x %#x %#x; mux %#x\n", when,
	    rd(gcc + GDSC_PCIE0), rd(gcc + GDSC_PCIE0_PHY), rd(gcc + GDSC_COLLAPSE_VOTE), rd(gcc + VOTE_PCIE0),
	    rd(gcc + VOTE_PHY_AUX), rd(gcc + VOTE_PHY_RCHNG), rd(gcc + PIPE_MUX));
	for (unsigned i = 0; i < sizeof(branches) / sizeof(branches[0]); i++) {
		uint32_t v = rd(gcc + branches[i].halt);

		hakios_say("pcie:   clock %s: %#x (%s)\n", branches[i].name, v, (v & CLOCK_OFF) ? "off" : "on");
	}
	hakios_say("pcie:   sources: aux %#x/%#x, PHY aux %#x/%#x, PHY refgen %#x/%#x; resets %#x %#x\n", rd(gcc + RCG_AUX),
	    rd(gcc + RCG_AUX + 4), rd(gcc + RCG_PHY_AUX), rd(gcc + RCG_PHY_AUX + 4), rd(gcc + RCG_PHY_RCHNG),
	    rd(gcc + RCG_PHY_RCHNG + 4), rd(gcc + BCR_PCIE0), rd(gcc + BCR_PCIE0_PHY));
}

static bool
gdsc_on(const char *name, uint32_t gdscr, uint32_t vote_bit)
{
	wr(gcc + GDSC_COLLAPSE_VOTE, rd(gcc + GDSC_COLLAPSE_VOTE) & ~vote_bit);
	wr(gcc + gdscr, rd(gcc + gdscr) & ~1u);
	for (int i = 0; i < 1000; i++) {
		if (rd(gcc + gdscr) & GDSC_ON) {
			hakios_say("pcie:   power domain %s on (%#x)\n", name, rd(gcc + gdscr));
			return true;
		}
		sleep_us(10);
	}
	hakios_say("pcie:   power domain %s stays off (%#x)\n", name, rd(gcc + gdscr));
	return false;
}

/* a clock source: source and divider (2 x div - 1, in halves), then "update" */
static void
rcg_set(uint32_t rcg, uint32_t source, uint32_t div)
{
	wr(gcc + rcg + 4, (rd(gcc + rcg + 4) & ~0x71fu) | source << 8 | (div ? 2 * div - 1 : 0));
	wr(gcc + rcg, rd(gcc + rcg) | 1);
	for (int i = 0; i < 500 && (rd(gcc + rcg) & 1); i++) {
		sleep_us(10);
	}
}

static bool
branch_wait(const struct branch *b)
{
	if (b->skip) {
		return true;
	}
	for (int i = 0; i < 500; i++) {
		if (!(rd(gcc + b->halt) & CLOCK_OFF)) {
			return true;
		}
		sleep_us(10);
	}
	hakios_say("pcie:   clock %s stays off (%#x)\n", b->name, rd(gcc + b->halt));
	return false;
}

/* ---- the controller (pci-msm.c's registers) ------------------------------------------------------------- */

#define PARF_PHYS               0x01c00000UL
#define PHY_PHYS                0x01c06000UL
#define DBI_PHYS                0x400000000ULL
#define ELBI_PHYS               0x400000f20ULL
#define IATU_PHYS               0x410000000ULL
#define PARF_SYS_CTRL           0x000
#define PARF_PHY_CTRL           0x040
#define PARF_MHI_CLOCK_RESET    0x174
#define PARF_AXI_MSTR_WR_HALT   0x1a8
#define PARF_LTSSM              0x1b0
#define PARF_INT_ALL_MASK       0x22c
#define PARF_CFG_BITS_3         0x2c4
#define PARF_DBI_BASE           0x350
#define PARF_SLV_ADDR_SIZE      0x358
#define PARF_ATU_BASE           0x634
#define PARF_DEVICE_TYPE        0x1000
#define PARF_CESTA_CONFIG       0x2c48          /* qcom,pcie-clkreq-offset: [0] the clock request to CESTA */
#define ELBI_SYS_STTS           0x08            /* [10] link up, [17:12] the link state machine's state */
#define DBI_LINK_CTRL_STATUS    0x80            /* PCIe capability at 0x70, + 0x10 */
#define DBI_LINK_CTRL2          0xa0            /* + 0x30: [3:0] target speed */
#define DBI_GEN3_GEN2_CTRL      0x80c
#define DBI_MISC_CONTROL        0x8bc
#define PHY_STATUS              0x1414          /* the PCS's status: [7] set while the PHY is not ready */
#define PHY_STATUS_NOT_READY    (1u << 7)
#define ENDPOINT_WINDOW         (DBI_PHYS + 0x100000)   /* bus 1's configuration space, through iATU region 0 */

#include "pcie_phy.h"

static void
show_link(const char *when)
{
	uint32_t s = rd(elbi + ELBI_SYS_STTS);

	hakios_say("pcie: %s: ELBI status %#x (link %s, state %u), link control/status %#x, PARF LTSSM %#x, PHY status %#x\n",
	    when, s, (s & 0x400) ? "UP" : "down", (s >> 12) & 0x3f, rd(dbi + DBI_LINK_CTRL_STATUS), rd(parf + PARF_LTSSM),
	    rd(phy + PHY_STATUS));
}

/*
 * Both ends' error registers (AER, at 0x100 in both configuration spaces, and the PCIe capability's device status at
 * 0x7a): said, then cleared (all of them write-1-to-clear), so that the next look shows what happened in between. Why
 * the boot ROM gets only part of the SBL: a link that corrupts packets shows as receiver errors, bad TLPs or DLLPs and
 * replays (correctable, bits 0 6 7 8 12); reads refused on the way in as completion timeouts, unexpected completions,
 * malformed packets or unsupported requests (uncorrectable, bits 14 16 18 20) -- with the first one's header logged.
 */
static void
show_errors(const char *when)
{
	static const char *const who[2] = { "root port", "radio" };
	const vm_offset_t base[2] = { dbi, endpoint };

	for (int s = 0; s < 2; s++) {
		uint32_t devsts, unc, cor;

		if (base[s] == 0 || (rd(base[s] + 0x100) & 0xffff) != 0x0001) {
			hakios_say("pcie: errors %s: %s has no AER at 0x100\n", when, who[s]);
			continue;
		}
		devsts = rd(base[s] + 0x78) >> 16;
		unc = rd(base[s] + 0x104);
		cor = rd(base[s] + 0x110);
		hakios_say("pcie: errors %s: %s: device status %#x, uncorrectable %#x, correctable %#x, AER control %#x, "
		    "header %08x %08x %08x %08x, link status %#x\n", when, who[s], devsts, unc, cor, rd(base[s] + 0x118),
		    rd(base[s] + 0x11c), rd(base[s] + 0x120), rd(base[s] + 0x124), rd(base[s] + 0x128), rd(base[s] + 0x80) >> 16);
		if (s == 0) {
			hakios_say("pcie: errors %s: root port: root error status %#x, source %#x\n", when, rd(base[s] + 0x130),
			    rd(base[s] + 0x134));
			wr(base[s] + 0x130, rd(base[s] + 0x130));
		}
		wr(base[s] + 0x104, unc);
		wr(base[s] + 0x110, cor);
		wr(base[s] + 0x78, (rd(base[s] + 0x78) & 0xffff) | (devsts & 0xf) << 16);
	}
}

/*
 * (2026-12-04) the same words for the Wi-Fi driver's log, read only (nothing cleared): per end (0 root port, 1 radio)
 * DevCtl|DevSts << 16, DevCtl2, AER uncorrectable / correctable status, the first error's header. All zero while the
 * link is down: the radio's configuration space is not touched then.
 */
void hakios_pcie_error_words(uint32_t w[2][8]);
void
hakios_pcie_error_words(uint32_t w[2][8])
{
	const vm_offset_t base[2] = { dbi, endpoint };

	for (int s = 0; s < 2; s++) {
		for (int k = 0; k < 8; k++) {
			w[s][k] = 0;
		}
	}
	if (dbi == 0 || elbi == 0 || (rd(elbi + ELBI_SYS_STTS) & 0x400) == 0) {
		return;
	}
	for (int s = 0; s < 2; s++) {
		if (base[s] == 0) {
			continue;
		}
		w[s][0] = rd(base[s] + 0x78);
		w[s][1] = rd(base[s] + 0x98);
		if ((rd(base[s] + 0x100) & 0xffff) == 0x0001) {
			w[s][2] = rd(base[s] + 0x104);
			w[s][3] = rd(base[s] + 0x110);
			w[s][4] = rd(base[s] + 0x11c);
			w[s][5] = rd(base[s] + 0x120);
			w[s][6] = rd(base[s] + 0x124);
			w[s][7] = rd(base[s] + 0x128);
		}
	}
}

/* (2026-12-05) the root port's own receive-side state (build-rootdbg.sh): DWC port logic and PARF status, read only */
void hakios_pcie_root_debug(uint32_t w[16]);
void
hakios_pcie_root_debug(uint32_t w[16])
{
	static const uint16_t d[6] = { 0x728, 0x72c, 0x730, 0x734, 0x738, 0x73c };
	static const uint16_t f[10] = { 0x24, 0x28, 0x224, 0x230, 0x500, 0x1a8, 0x4a0, 0x1b0, 0xc0c, 0xc10 };

	for (int k = 0; k < 16; k++) {
		w[k] = 0;
	}
	if (dbi == 0 || parf == 0) {
		return;
	}
	for (int k = 0; k < 6; k++) {
		w[k] = rd(dbi + d[k]);
	}
	for (int k = 0; k < 10; k++) {
		w[6 + k] = rd(parf + f[k]);
	}
}

/* ---- the steps ---------------------------------------------------------------------------------------- */

static bool
step_survey(void)
{
	show_gcc("as found");
	show_pin("wlan-en", PIN_WLAN_EN);
	show_pin("sw-ctrl", PIN_SW_CTRL);
	show_pin("sw-ctrl-wl-cx", PIN_SW_CTRL_WL_CX);
	show_pin("perst", PIN_PERST);
	show_pin("clkreq", PIN_CLKREQ);
	show_pin("wake", PIN_WAKE);
	for (unsigned i = 0; i < sizeof(supplies) / sizeof(supplies[0]); i++) {
		hakios_say("pcie:   supply %s: %s at %#x\n", supplies[i].what, supplies[i].name, rpmh_address(supplies[i].name));
	}
	rpmh_list("rfclk");
	rpmh_list("lnbbclk");
	/* Linux's clk-rpmh.c names kaanapali's clocks C1A_E0 (RF_CLK1) to C8A_E0 (LN_BB_CLK3), C11A_E0: these too */
	rpmh_list("C");
	return true;
}

/*
 * The way from PCIe to memory kept open, as Android's cnss2 and pci-msm vote it (interconnects "pcie_to_memnoc",
 * "memnoc_to_ddr"): Linux's kaanapali interconnect tables put xm_pcie -> qns_pcie_gemnoc (BCM SN4) -> qnm_pcie (SH1,
 * an on/off BCM: bit 0) -> qns_llcc (SH0) -> ebi (MC0; ACV, bit 3). Each BCM's command: commit (bit 30), valid
 * (29), vote x (average) << 14 | vote y (peak), 14 bits each. SH0 and MC0 are kept alive for the processors anyway;
 * a modest vote on them too. Without these the radio's boot ROM read its SBL only in part before it gave up.
 */
static bool vote_quiet;
static void
vote_bandwidth(void)
{
	uint32_t bw = 0;

	PE_parse_boot_argn("pcie_bw", &bw, sizeof(bw));	/* (2026-12-05) SN4/SH0/MC0 voted bw (1..16383) */
	static const struct {
		const char *name;
		uint32_t x, y;
	} bcms[] = {
		/* (11-14 23:10) SH0/MC0 0x400 as the modem's votes (hakios.adsp.c bcms()): one RPMh client, the last vote wins, and
		 * 0x200 here halved the IPA's way to memory once the radio came up after the modem (cellular downlink lost) */
		{ "SN4", 0x800, 0x800 }, { "SH1", 1, 1 }, { "SH0", 0x400, 0x400 }, { "MC0", 0x400, 0x400 }, { "ACV", 8, 8 },
	};
	static const struct {
		const char *name;
		uint32_t x, y;
	} dada_bcms[] = {
		{ "SN4", 0x1000, 0x1000 }, { "SH1", 1, 1 }, { "SH0", 0x1000, 0x1000 }, { "MC0", 0x1000, 0x1000 }, { "ACV", 1, 1 },
	};

	for (unsigned i = 0; i < sizeof(bcms) / sizeof(bcms[0]); i++) {
		uint32_t address = rpmh_address(bcms[i].name);
		uint32_t x = dada() ? dada_bcms[i].x : bcms[i].x, y = dada() ? dada_bcms[i].y : bcms[i].y;
		if (bw >= 1 && bw <= 0x3fff && i != 1 && i != 4) {	/* not SH1 (on/off) nor ACV (a mask) */
			x = y = bw;
		}
		uint32_t data = 1u << 30 | 1u << 29 | (x & 0x3fff) << 14 | (y & 0x3fff);

		if (address == 0) {
			hakios_say("pcie:   bandwidth: no %s in the command database\n", bcms[i].name);
			continue;
		}
		if (vote_quiet) {
			(void)rpmh_write(&address, &data, 1);
			continue;
		}
		hakios_say("pcie:   bandwidth: %s (%#x) <- %#x: %s\n", bcms[i].name, address, data,
		    rpmh_write(&address, &data, 1) ? "voted" : "FAILED");
	}
}

/* (2026-12-05) boot-arg pcie_revote=1: the radio's votes again, quietly (nw.c's alive beat): the last vote wins */
void hakios_pcie_revote(void);
void
hakios_pcie_revote(void)
{
	static uint32_t on = 2;

	if (on == 2) {
		on = 0;
		PE_parse_boot_argn("pcie_revote", &on, sizeof(on));
	}
	if (on == 1) {
		vote_quiet = true;
		vote_bandwidth();
		vote_quiet = false;
	}
}

/*
 * For the chip's Bluetooth half (bsd/dev/hakios.bt.c): the same supplies (the tree's bt_peach node names the
 * Wi-Fi's own rails) and the reference clock, without the Wi-Fi's enable pin or PCIe. True when all are on.
 */
static bool supply_on(const struct supply *s);
static void map_registers(void);

/*
 * The reference clock's calibration for the radio: qcom,cnss-peach's wcal-pbs-supply, the PMK8850's "WCAL" sequence
 * (its PBS, the PMIC's programmable boot sequencer) asked of RPMh as a regulator with no voltage, resource "vrm.wcal"
 * (rpmh-regulator-vrm-wcal, qcom,rpmh-pbs-regulator): enabled, the PMIC runs it. Never done here until 2026-10-31,
 * when the radio's boot ROM was seen reading its own fuses differently at every run (its serial number 23 ways in 40
 * runs) and refusing an SBL that arrived whole: fuses are sensed against the clock this calibrates. boot-arg
 * pcie_wcal=0: not done.
 */
static void
wcal_on(void)
{
	static const char *const names[] = { "vrm.wcal", "wcal" };
	/* off unless asked: Android's cnss2 enables wcal_pbs only from its event work, once the firmware runs (its XO
	 * trim indication), not before the boot ROM (cnss2.ko, cnss_driver_event_work) */
	uint32_t base = 0, wanted = 0, one = 1, address;

	PE_parse_boot_argn("pcie_wcal", &wanted, sizeof(wanted));
	if (wanted == 0) {
		hakios_say("pcie:   XO calibration (wcal) left alone\n");
		return;
	}
	for (unsigned i = 0; i < sizeof(names) / sizeof(names[0]) && base == 0; i++) {
		base = rpmh_address(names[i]);
	}
	if (base == 0) {
		hakios_say("pcie:   XO calibration: no wcal in the command database; of its likely names:\n");
		rpmh_list("vrm");
		rpmh_list("wcal");
		return;
	}
	/* one register, not a regulator's three: vrm.aoss, vrm.soc and vrm.wcal are 4 bytes apart (0x47800, 4, 8) */
	address = base;
	hakios_say("pcie:   XO calibration (wcal at %#x): %s\n", base, rpmh_write(&address, &one, 1) ? "asked" : "FAILED");
	sleep_ms(20);
}

/*
 * the chip's sleep clock: PMK8850 GPIO 3, the DT's "alt-sleep-clk-default-state" (function func1, output enabled, power
 * source 0; Android's pinctrl applies it, UniXNU-sheng switches the same pin on "before the PMU is powered"). Looked at
 * (read only) by default; boot-arg pmic_sleepclk=2 sets it when it is not already so, =0 does not look at all.
 */
static void
sleep_clock(void)
{
	uint32_t sleepclk = 1;

	PE_parse_boot_argn("pmic_sleepclk", &sleepclk, sizeof(sleepclk));
	if (sleepclk != 0) {
		hakios_pmic_gpio_func(0, 0, 0xb800, 3, 2, sleepclk >= 2);
	}
}

bool
hakios_pcie_chip_supplies_on(void)
{
	uint32_t clock = 0;

	/* the Bluetooth half's own, beside the Wi-Fi's: its antenna LDO (bt_peach's qcom,bt-ant-ldo-supply, 1.8 V) */
	static const struct supply antenna = { "bt antenna (pmr735d_l6)", "L6K_E1", 1800, 1800, true };

	map_registers();
	sleep_clock();
	for (unsigned i = 0; i < sizeof(supplies) / sizeof(supplies[0]); i++) {
		if (!supply_on(&supplies[i])) {
			return false;
		}
		sleep_ms(1);
	}
	if (!supply_on(&antenna)) {
		return false;
	}
	for (unsigned i = 0; i < sizeof(rf_clock_names) / sizeof(rf_clock_names[0]) && clock == 0; i++) {
		clock = rpmh_address(rf_clock_names[i]);
	}
	if (clock != 0) {
		uint32_t address = clock + 4, one = 1;

		return rpmh_write(&address, &one, 1);
	}
	return false;
}

static bool
step_radio_on(void)
{
	uint32_t clock = 0;
	const char *clock_name = NULL;

	gpio_output(PIN_PERST, false);                  /* the radio held in PCIe reset meanwhile */
	/* off first: a run before this one (the loader restarts warm) may have left it on, its boot ROM long past */
	gpio_output(PIN_WLAN_EN, false);
	/*
	 * ... and the chip's Bluetooth half held off, as cnss2 does before it powers the Wi-Fi ("Disabling BT_EN"):
	 * qcom,bt-en-gpio, GPIO5 of the PMH0104 (slave 9, SPMI bus 1, GPIOs from 0x8800). boot-arg pcie_bten=2: left
	 * as it is; pcie_bten=1: driven high instead
	 */
	{
		uint32_t bten = 0;
		int was = -1;

		PE_parse_boot_argn("pcie_bten", &bten, sizeof(bten));
		if (bten != 2) {
			hakios_say("pcie:   BT_EN: %s\n", hakios_pmic_gpio_set(1, 9, 0x8800, 5, bten == 1, &was) == 0 ?
			    "set" : "NOT set");
		} else if (radio_cycling) {
			/*
			 * 2026-11-09: a Wi-Fi restart's cycle takes BT_EN down too (boot-arg nw_btcycle=0: not), so that the chip is
			 * really off: with BT_EN high its power manager stayed up through the supplies' cut and the Wi-Fi firmware
			 * never came back. hakios.nw.c brings Bluetooth up again after the cycle (hakios_bt_recycle).
			 */
			uint32_t btcycle = 0;   /* (default off since 18:45, as in hakios.nw.c) */

			PE_parse_boot_argn("nw_btcycle", &btcycle, sizeof(btcycle));
			if (btcycle) {
				hakios_say("pcie:   BT_EN low for the power cycle: %s\n", hakios_pmic_gpio_set(1, 9, 0x8800, 5, 0, &was) == 0 ?
				    "done" : "NOT done");
			}
		}
	}
	sleep_ms(100);
	/*
	 * boot-arg pcie_cycle=MS: the radio's supplies and reference clock off for MS ms first, our votes withdrawn (in
	 * the reverse order). Its enable pin alone leaves the always-on rail and the rest up: the chip is never powered
	 * from cold here, while Android's boot ROM always starts so -- and ours refuses an SBL that arrives whole
	 * (2026-10-31).
	 */
	{
		uint32_t cycle = 0;

		/*
		 * a restart by the Wi-Fi runtime (hakios_pcie_radio_cycle): WLAN_EN low, half a second (12377: 16.5 cut the supplies
		 * and the clock too, 1500 ms -- see supply_stays()); boot-arg nw_cold=MS: those that may go, off for MS ms
		 */
		if (radio_cycling) {
			PE_parse_boot_argn("nw_cold", &cycle, sizeof(cycle));
			if (cycle == 0) {
				sleep_ms(400);
			}
		} else {
			PE_parse_boot_argn("pcie_cycle", &cycle, sizeof(cycle));
		}
		if (cycle != 0) {
			for (unsigned i = 0; i < sizeof(rf_clock_names) / sizeof(rf_clock_names[0]) && !supply_stays(""); i++) {
				uint32_t c = rpmh_address(rf_clock_names[i]), zero = 0;

				if (c != 0) {
					uint32_t address = c + 4;

					rpmh_write(&address, &zero, 1);
					break;
				}
			}
			for (int i = (int)(sizeof(supplies) / sizeof(supplies[0])) - 1; i >= 0; i--) {
				uint32_t base = rpmh_address(supplies[i].name), address = base + VRM_ENABLE, zero = 0;

				if (supply_stays(supplies[i].name)) {
					hakios_say("pcie:   supply %s stays on (the UFS's or Bluetooth's as well)\n", supplies[i].what);
					continue;
				}
				if (base != 0) {
					hakios_say("pcie:   supply %s off: %s\n", supplies[i].what, rpmh_write(&address, &zero, 1) ? "asked" :
					    "FAILED");
				}
				sleep_ms(1);
			}
			sleep_ms(cycle);
		}
	}
	sleep_clock();
	for (unsigned i = 0; i < sizeof(supplies) / sizeof(supplies[0]); i++) {
		if (dada() && strcmp(supplies[i].name, "L3K_E1") == 0) {
			hakios_say("pcie:   (dada) supply %s not voted\n", supplies[i].what);
			continue;
		}
		if (!supply_on(&supplies[i])) {
			return false;
		}
		sleep_ms(1);
	}
	{	/* (2026-12-05) boot-arg pcie_antldo=1: Bluetooth's antenna LDO with the Wi-Fi rails (Android: on, 1700 mV fast) */
		uint32_t ant = 0, rails = 0;

		PE_parse_boot_argn("pcie_antldo", &ant, sizeof(ant));
		PE_parse_boot_argn("pcie_rails", &rails, sizeof(rails));
		if (ant != 0) {
			static const struct supply antenna_ldo = { "bt antenna (pmr735d_l6)", "L6K_E1", 1700, 1800, true };

			aspm_say("pcie: rails: antenna LDO L6K at 1700 mV: %s\n", supply_on(&antenna_ldo) ? "voted" : "FAILED");
		}
		aspm_say("pcie: rails: %u voted (pcie_rails=%u: S7F %s, SMPS mode %s), antenna LDO %s\n",
		    (unsigned)(sizeof(supplies) / sizeof(supplies[0])), rails, rails ? "1224 mV" : "1328 mV",
		    rails ? "left as is (S7F PWM)" : "PWM", ant ? "on" : "not voted here");
	}
	for (unsigned i = 0; i < sizeof(rf_clock_names) / sizeof(rf_clock_names[0]) && clock == 0; i++) {
		clock = rpmh_address(rf_clock_names[i]);
		clock_name = rf_clock_names[i];
	}
	if (clock == 0) {
		hakios_say("pcie: no reference clock in the command database\n");
		return false;
	} else {
		uint32_t address = clock + 4, one = 1;

		if (!rpmh_write(&address, &one, 1)) {
			return false;
		}
		hakios_say("pcie:   reference clock %s on (%#x)\n", clock_name, clock);
	}
	wcal_on();
	/* (12377: once -- the vote is this processor's only one for the memory, the camera's while it streams: a restart of the
	 * radio would put it down to ours) */
	if (!radio_cycling) {
		vote_bandwidth();
	}
	sleep_ms(5);
	if (dada()) {
		gpio_output(PIN_PERST, false);
		gpio_output(PIN_WLAN_EN, false);
		sleep_ms(150);
	}
	gpio_output(PIN_WLAN_EN, true);
	sleep_ms(dada() ? 100 : 50);
	show_pin("wlan-en", PIN_WLAN_EN);
	show_pin("sw-ctrl", PIN_SW_CTRL);
	show_pin("sw-ctrl-wl-cx", PIN_SW_CTRL_WL_CX);
	return true;
}

static bool
step_power_domains(void)
{
	bool ok = gdsc_on("PCIe 0", GDSC_PCIE0, 1u << 0) && gdsc_on("PCIe 0 PHY", GDSC_PCIE0_PHY, 1u << 2);

	show_gcc("power domains on");
	return ok;
}

static bool
step_clocks(void)
{
	bool ok = true;

	rcg_set(RCG_AUX, 0, 1);
	rcg_set(RCG_PHY_AUX, 0, 1);
	rcg_set(RCG_PHY_RCHNG, 6, 3);
	wr(gcc + VOTE_PCIE0, rd(gcc + VOTE_PCIE0) | VOTE_PCIE0_SLV_AXI | VOTE_PCIE0_MSTR_AXI | VOTE_PCIE0_CFG_AHB |
	    VOTE_PCIE0_AUX | VOTE_PCIE0_SLV_Q2A);
	wr(gcc + VOTE_PHY_AUX, rd(gcc + VOTE_PHY_AUX) | 1u << 31);
	wr(gcc + VOTE_PHY_RCHNG, rd(gcc + VOTE_PHY_RCHNG) | 1u << 22);
	for (unsigned i = 0; i < 7; i++) {         /* all but the pipe clock, which the PHY makes */
		ok = branch_wait(&branches[i]) && ok;
	}
	/* the controller and the PHY reset (msm_pcie_core_phy_reset) */
	wr(gcc + BCR_PCIE0, 1);
	wr(gcc + BCR_PCIE0_PHY, 1);
	sleep_ms(1);
	wr(gcc + BCR_PCIE0_PHY, 0);
	wr(gcc + BCR_PCIE0, 0);
	sleep_ms(1);
	show_gcc("clocks on");
	return ok;
}

static bool
step_phy(void)
{
	/* the controller's registers are reachable once its clocks run: the first look */
	hakios_say("pcie: PARF: system control %#x, PHY control %#x, LTSSM %#x, clock request to CESTA %#x\n",
	    rd(parf + PARF_SYS_CTRL), rd(parf + PARF_PHY_CTRL), rd(parf + PARF_LTSSM), rd(parf + PARF_CESTA_CONFIG));
	/* not CESTA's: the clock request is the controller's (pci-msm.c, msm_pcie_parf_cesta_config()'s other branch) */
	wr(parf + PARF_CESTA_CONFIG, rd(parf + PARF_CESTA_CONFIG) & ~1u);
	wr(parf + PARF_PHY_CTRL, rd(parf + PARF_PHY_CTRL) & ~1u);       /* the PHY out of its power down */
	for (unsigned i = 0; i < sizeof(pcie0_phy_sequence) / sizeof(pcie0_phy_sequence[0]); i++) {
		wr(phy + pcie0_phy_sequence[i].offset, pcie0_phy_sequence[i].value);
		if (pcie0_phy_sequence[i].delay) {
			sleep_us(pcie0_phy_sequence[i].delay);
		}
	}
	sleep_ms(1);
	/* the pipe clock: from the PHY, then on */
	wr(gcc + PIPE_MUX, 0);
	wr(gcc + VOTE_PCIE0, rd(gcc + VOTE_PCIE0) | VOTE_PCIE0_PIPE);
	for (int i = 0; i < 10; i++) {
		if (!(rd(phy + PHY_STATUS) & PHY_STATUS_NOT_READY)) {
			break;
		}
		sleep_ms(1);
	}
	branch_wait(&branches[7]);
	hakios_say("pcie: PHY status %#x (%s), pipe clock %#x\n", rd(phy + PHY_STATUS),
	    (rd(phy + PHY_STATUS) & PHY_STATUS_NOT_READY) ? "NOT ready" : "ready", rd(gcc + branches[7].halt));
	return !(rd(phy + PHY_STATUS) & PHY_STATUS_NOT_READY);
}

static bool
step_link(void)
{
	uint32_t s = 0, android = 0, gen = 1;

	/* root complex mode; clocks and resets of the core; its interrupts all masked (nothing listens) */
	wr(parf + PARF_DEVICE_TYPE, 4);
	wr(parf + PARF_SYS_CTRL, 0x365e);
	wr(parf + PARF_MHI_CLOCK_RESET, rd(parf + PARF_MHI_CLOCK_RESET) | 1u << 4);
	wr(parf + PARF_INT_ALL_MASK, 0);
	/* where the core's own registers and its address translation are, and no mirroring of them */
	wr(parf + PARF_DBI_BASE, (uint32_t)DBI_PHYS);
	wr(parf + PARF_DBI_BASE + 4, (uint32_t)(DBI_PHYS >> 32));
	wr(parf + PARF_ATU_BASE, (uint32_t)IATU_PHYS);
	wr(parf + PARF_ATU_BASE + 4, (uint32_t)(IATU_PHYS >> 32));
	wr(parf + PARF_SLV_ADDR_SIZE, 0);
	wr(parf + PARF_SLV_ADDR_SIZE + 4, 0x80000000);
	wr(parf + PARF_AXI_MSTR_WR_HALT, rd(parf + PARF_AXI_MSTR_WR_HALT) | 1u << 31);
	wr(parf + PARF_CFG_BITS_3, rd(parf + PARF_CFG_BITS_3) & ~1u);
	/*
	 * boot-arg pcie_android=1: the rest of what pci-msm's msm_pcie_enable_link() writes there -- L1 allowed
	 * (PARF_PM_CTRL bit 5 clear), link width upscaling (PARF_CFG_BITS_3 bit 8, the core's lane skew bit 5), and the
	 * master's write halt on a change of BDF off (0x4a0, which some parts have on out of reset)
	 */
	if (PE_parse_boot_argn("pcie_android", &android, sizeof(android)) && android != 0) {
		wr(parf + 0x20, rd(parf + 0x20) & ~(1u << 5));
		wr(parf + PARF_CFG_BITS_3, rd(parf + PARF_CFG_BITS_3) | 1u << 8);
		wr(dbi + 0x714, rd(dbi + 0x714) | 1u << 5);
		wr(parf + 0x4a0, rd(parf + 0x4a0) & ~1u);
		hakios_say("pcie:   as Android: PM_CTRL %#x, CFG_BITS_3 %#x, BDF halt %#x\n", rd(parf + 0x20),
		    rd(parf + PARF_CFG_BITS_3), rd(parf + 0x4a0));
	}
	/* Gen 1 asked for (boot-arg pcie_gen=N: Gen N; Android trains Gen 3 and scales down to Gen 2 when idle) */
	PE_parse_boot_argn("pcie_gen", &gen, sizeof(gen));
	gen = gen < 1 || gen > 3 ? 1 : gen;
	wr(dbi + DBI_MISC_CONTROL, rd(dbi + DBI_MISC_CONTROL) | 1);
	wr(dbi + DBI_LINK_CTRL2, (rd(dbi + DBI_LINK_CTRL2) & ~0xfu) | gen);
	wr(dbi + DBI_MISC_CONTROL, rd(dbi + DBI_MISC_CONTROL) & ~1u);
	wr(dbi + DBI_GEN3_GEN2_CTRL, (rd(dbi + DBI_GEN3_GEN2_CTRL) & ~0x1f00u) | 1u << 8);
	show_link("before training");
	/* the radio out of reset (qcom,ep-latency 10 ms before, then perst-delay), and the link trained */
	sleep_ms(10);
	gpio_output(PIN_PERST, true);
	sleep_ms(10);
	wr(parf + PARF_LTSSM, rd(parf + PARF_LTSSM) | 1u << 8);
	for (int i = 0; i < 40; i++) {
		sleep_ms(5);
		s = rd(elbi + ELBI_SYS_STTS);
		if ((s & 0x400) && (rd(dbi + DBI_LINK_CTRL_STATUS) & (1u << 29))) {
			break;
		}
	}
	show_link("after training");
	return (s & 0x400) != 0;
}

static bool
step_config(void)
{
	vm_offset_t window;
	uint32_t id, class;

	/* iATU region 0: configuration requests of type 0 to bus 1 through 1 MB above the core's own registers */
	wr(iatu + 0x04, 0);
	wr(iatu + 0x00, 4);                                     /* type 0 configuration */
	wr(iatu + 0x08, (uint32_t)ENDPOINT_WINDOW);
	wr(iatu + 0x0c, (uint32_t)(ENDPOINT_WINDOW >> 32));
	wr(iatu + 0x10, (uint32_t)(ENDPOINT_WINDOW + 0xfffff));
	wr(iatu + 0x04, 1u << 31 | 1u << 28);                   /* on, "shift" mode: offset = bus/device/function/register */
	window = ml_io_map((vm_offset_t)ENDPOINT_WINDOW, 0x1000);
	id = rd(window + 0);
	class = rd(window + 8);
	hakios_say("pcie: the radio's configuration space: vendor %#x, device %#x, class %#x, revision %#x, BAR0 %#x\n",
	    id & 0xffff, id >> 16, class >> 8, class & 0xff, rd(window + 0x10));
	if (id == 0x110e17cb) {
		hakios_say("pcie: THE RADIO ANSWERS: 17cb:110e (Qualcomm peach)\n");
	}
	endpoint = window;
	return id != 0xffffffff && id != 0;
}

/*
 * Step 8: the radio's registers. BAR0 (64-bit memory) sized and placed at the start of the controller's memory
 * window (ranges: 0x40300000, 61 MB, PCI address = processor address), which iATU region 1 sends out as memory
 * requests; the root port's bridge window and bus numbers set to match; memory decoding and bus mastering on
 * both sides. What is read through it: the start of MHI's registers (the MHI specification's layout), which is
 * where the radio's firmware is loaded from next.
 */
#define MEM_WINDOW              0x40300000UL
#define MEM_WINDOW_SIZE         0x3d00000UL

static bool
step_bar(void)
{
	uint32_t low, size;
	uint64_t bar;
	vm_offset_t regs;

	/* BAR0's size: all ones written, what sticks read back */
	wr(endpoint + 0x10, 0xffffffff);
	wr(endpoint + 0x14, 0xffffffff);
	low = rd(endpoint + 0x10);
	size = ~(low & ~0xfu) + 1;
	if (size == 0 || size > MEM_WINDOW_SIZE) {
		hakios_say("pcie: BAR0 reads %#x after all ones: a size of %#x does not fit\n", low, size);
		return false;
	}
	bar = (MEM_WINDOW + size - 1) & ~(uint64_t)(size - 1);
	wr(endpoint + 0x10, (uint32_t)bar | (low & 0xf));
	wr(endpoint + 0x14, (uint32_t)(bar >> 32));
	hakios_say("pcie: BAR0: %#x bytes, placed at %#llx (reads %#x %#x)\n", size, bar, rd(endpoint + 0x10), rd(endpoint + 0x14));
	/* boot-arg pcie_android=1: BAR2 (64-bit, at 0x18) too, where Android has it -- the window's start, below BAR0 */
	{
		uint32_t android = 0, low2, size2;

		if (PE_parse_boot_argn("pcie_android", &android, sizeof(android)) && android != 0) {
			wr(endpoint + 0x18, 0xffffffff);
			wr(endpoint + 0x1c, 0xffffffff);
			low2 = rd(endpoint + 0x18);
			size2 = ~(low2 & ~0xfu) + 1;
			if (size2 != 0 && MEM_WINDOW + size2 <= bar) {
				wr(endpoint + 0x18, (uint32_t)MEM_WINDOW | (low2 & 0xf));
				wr(endpoint + 0x1c, 0);
			} else {
				wr(endpoint + 0x18, low2 & 0xf);
				wr(endpoint + 0x1c, 0);
			}
			hakios_say("pcie: BAR2: %#x bytes, reads %#x %#x\n", size2, rd(endpoint + 0x18), rd(endpoint + 0x1c));
		}
	}

	/* iATU region 1: memory requests for the window */
	wr(iatu + 0x200 + 0x04, 0);
	wr(iatu + 0x200 + 0x00, 0);                             /* memory */
	wr(iatu + 0x200 + 0x08, (uint32_t)MEM_WINDOW);
	wr(iatu + 0x200 + 0x0c, 0);
	wr(iatu + 0x200 + 0x10, (uint32_t)(MEM_WINDOW + MEM_WINDOW_SIZE - 1));
	wr(iatu + 0x200 + 0x14, (uint32_t)MEM_WINDOW);          /* to the same PCI address */
	wr(iatu + 0x200 + 0x18, 0);
	wr(iatu + 0x200 + 0x04, 1u << 31);

	/* the root port: buses 0 -> 1 -> 1, the memory window, memory and bus mastering on */
	wr(dbi + 0x18, (rd(dbi + 0x18) & 0xff000000u) | 1u << 16 | 1u << 8 | 0);
	wr(dbi + 0x20, ((uint32_t)(MEM_WINDOW + MEM_WINDOW_SIZE - 1) & 0xfff00000u) | (uint32_t)MEM_WINDOW >> 16);
	wr(dbi + 0x04, rd(dbi + 0x04) | 1u << 1 | 1u << 2);
	/* the radio: memory and bus mastering on */
	wr(endpoint + 0x04, rd(endpoint + 0x04) | 1u << 1 | 1u << 2);
	hakios_say("pcie: command: root port %#x, radio %#x\n", rd(dbi + 0x04) & 0xffff, rd(endpoint + 0x04) & 0xffff);

	/*
	 * boot-arg pcie_mrrs=128|256|512: the radio's Max Read Request Size (its PCIe capability's device control, bits
	 * 14:12). Its boot ROM asks for the SBL in reads of up to 512 bytes (Android's MRRS too), and what it wrote into
	 * its RAM held only the first 64 to 128 bytes of the image, then zeros (2026-10-30): as if only the first
	 * completion of a split read came back. With 128 every read is one completion.
	 */
	{
		uint32_t mrrs = 0, cap = rd(endpoint + 0x34) & 0xfc, off = 0;

		/*
		 * boot-arg pcie_devctl_off=MASK: these bits of the radio's device control cleared too -- 0x10 relaxed ordering,
		 * 0x800 no snoop (both on as the radio comes up, 0x2810). With 128-byte reads the SBL's code segment came through
		 * for 5952 bytes and then stopped (2026-10-31): reordered completions are one thing a boot ROM may not take.
		 */
		if (PE_parse_boot_argn("pcie_devctl_off", &off, sizeof(off)) && off != 0) {
			for (int n = 0; n < 16 && cap != 0 && (rd(endpoint + cap) & 0xff) != 0x10; n++) {
				cap = (rd(endpoint + cap) >> 8) & 0xfc;
			}
			if (cap != 0 && (rd(endpoint + cap) & 0xff) == 0x10) {
				uint32_t before = rd(endpoint + cap + 8);

				wr(endpoint + cap + 8, before & ~(off & 0xffffu));
				hakios_say("pcie: the radio's device control %#x -> %#x (bits %#x off)\n", before & 0xffff,
				    rd(endpoint + cap + 8) & 0xffff, off);
			}
			cap = rd(endpoint + 0x34) & 0xfc;
		}
		if (PE_parse_boot_argn("pcie_mrrs", &mrrs, sizeof(mrrs)) && mrrs != 0) {
			for (int n = 0; n < 16 && cap != 0 && (rd(endpoint + cap) & 0xff) != 0x10; n++) {
				cap = (rd(endpoint + cap) >> 8) & 0xfc;
			}
			if (cap != 0 && (rd(endpoint + cap) & 0xff) == 0x10) {
				uint32_t code = mrrs >= 512 ? 2 : mrrs >= 256 ? 1 : 0, before = rd(endpoint + cap + 8);

				wr(endpoint + cap + 8, (before & ~(7u << 12)) | code << 12);
				hakios_say("pcie: the radio's MRRS: device control %#x -> %#x (%u bytes)\n", before & 0xffff,
				    rd(endpoint + cap + 8) & 0xffff, 128u << code);
			} else {
				hakios_say("pcie: the radio's PCIe capability NOT FOUND: MRRS left as it is\n");
			}
		}
	}

	/*
	 * boot-arg pcie_aspm=N (2026-11-12, work/wifi-scripts/add-aspm.py): the link's power saving. 1 = ASPM L1 on both
	 * ends (+ PARF_PM_CTRL bit 5 clear), 2 = the L1 substates as both ends support them (programmed as Linux's
	 * aspm.c), 4 = common clock configuration and a retrain first. Without it LNKCTL is 0 and the link stays in L0.
	 */
	{
		uint32_t aspm = 0;

		if (PE_parse_boot_argn("pcie_aspm", &aspm, sizeof(aspm)) && aspm != 0) {
			aspm_len = 0;
			aspm_text[0] = 0;
			static const char *const who[2] = { "root port", "radio" };
			static const uint32_t scale_us[4] = { 2, 10, 100, 0 };
			const vm_offset_t base[2] = { dbi, endpoint };
			uint32_t cap[2] = { 0, 0 }, sub[2] = { 0, 0 }, v;

			for (int s = 0; s < 2; s++) {
				uint32_t p = rd(base[s] + 0x34) & 0xfc;

				for (int i = 0; i < 48 && p != 0; i++) {
					v = rd(base[s] + p);
					if ((v & 0xff) == 0x10) {
						cap[s] = p;
						break;
					}
					p = (v >> 8) & 0xfc;
				}
				p = 0x100;
				for (int i = 0; i < 48 && p != 0; i++) {
					v = rd(base[s] + p);
					if (v == 0 || v == 0xffffffff) {
						break;
					}
					if ((v & 0xffff) == 0x1e) {
						sub[s] = p;
						break;
					}
					p = (v >> 20) & 0xffc;
				}
				if (cap[s] != 0) {
					aspm_say("pcie: aspm %u: %s before: PCIe capability at %#x: LNKCAP %#x LNKCTL/STA %#x DEVCAP2 %#x DEVCTL2 %#x\n",
					    aspm, who[s], cap[s], rd(base[s] + cap[s] + 0x0c), rd(base[s] + cap[s] + 0x10),
					    rd(base[s] + cap[s] + 0x24), rd(base[s] + cap[s] + 0x28));
				}
				if (sub[s] != 0) {
					aspm_say("pcie: aspm %u: %s before: L1 substates at %#x: capability %#x control 1 %#x control 2 %#x\n",
					    aspm, who[s], sub[s], rd(base[s] + sub[s] + 4), rd(base[s] + sub[s] + 8), rd(base[s] + sub[s] + 12));
				}
			}
			if (cap[0] == 0 || cap[1] == 0) {
				aspm_say("pcie: aspm: a PCIe capability NOT FOUND (root port %#x, radio %#x): nothing changed\n", cap[0], cap[1]);
			} else {
				wr(parf + 0x20, rd(parf + 0x20) & ~(1u << 5));
				aspm_say("pcie: aspm: before: pin 103 configuration %#x level %u, PARF CLKREQ override %#x, CESTA word %#x, "
				    "SYS_CTRL %#x, PM_STTS %#x, core AUX_CLK_FREQ %#x, ACK_F_ASPM %#x\n", rd(GPIO_CFG(PIN_CLKREQ)),
				    rd(GPIO_IO(PIN_CLKREQ)) & 1, rd(parf + 0x2b0), rd(parf + PARF_CESTA_CONFIG), rd(parf + PARF_SYS_CTRL),
				    rd(parf + 0x24), rd(dbi + 0xb40), rd(dbi + 0x70c));
				if ((aspm & 16) != 0) {
					/* as Android: CLKREQ# is the controller's (function 1 = pcie0_clk_req_n, pull-up, 2 mA) */
					wr(GPIO_CFG(PIN_CLKREQ), (rd(GPIO_CFG(PIN_CLKREQ)) & GPIO_EGPIO_PRESENT ? GPIO_EGPIO_ENABLE : 0) | 3 | 1u << 2);
					aspm_say("pcie: aspm: as Android: pin 103 now %#x, level %u\n", rd(GPIO_CFG(PIN_CLKREQ)),
					    rd(GPIO_IO(PIN_CLKREQ)) & 1);
					aspm |= 1 | 2 | 4;
				}
				/* 4: both ends on the same reference clock: say so, and retrain (the L0s / L1 exit latencies depend on it) */
				if ((aspm & 4) != 0 && (rd(base[0] + cap[0] + 0x10) & rd(base[1] + cap[1] + 0x10) & (1u << 28)) != 0) {
					int i;

					for (int s = 0; s < 2; s++) {
						wr(base[s] + cap[s] + 0x10, (rd(base[s] + cap[s] + 0x10) & 0xffff) | 1u << 6);
					}
					wr(base[0] + cap[0] + 0x10, (rd(base[0] + cap[0] + 0x10) & 0xffff) | 1u << 5);
					for (i = 0; i < 100; i++) {
						sleep_ms(2);
						if ((rd(base[0] + cap[0] + 0x10) & (1u << 27)) == 0) {
							break;
						}
					}
					aspm_say("pcie: aspm: common clock set, retrained in %d ms: root port LNKCTL/STA %#x, radio %#x\n",
					    2 * (i + 1), rd(base[0] + cap[0] + 0x10), rd(base[1] + cap[1] + 0x10));
				}
				/* 2: the L1 substates, before L1 itself is switched on */
				if ((aspm & 2) != 0) {
					if (sub[0] == 0 || sub[1] == 0) {
						aspm_say("pcie: aspm: L1 substates capability NOT FOUND (root port %#x, radio %#x)\n", sub[0], sub[1]);
					} else {
						uint32_t c0 = rd(base[0] + sub[0] + 4), c1 = rd(base[1] + sub[1] + 4);
						uint32_t both = (c0 & c1 & 0x10) != 0 ? (c0 & c1 & 0xc) : 0;    /* [2] ASPM L1.2, [3] ASPM L1.1 */
						uint32_t cm = MAX((c0 >> 8) & 0xff, (c1 >> 8) & 0xff);
						uint32_t t0 = ((c0 >> 19) & 0x1f) * scale_us[(c0 >> 16) & 3];
						uint32_t t1 = ((c1 >> 19) & 0x1f) * scale_us[(c1 >> 16) & 3];
						uint32_t cw = t0 >= t1 ? c0 : c1, tpo = MAX(t0, t1);
						uint32_t ctl2 = ((cw >> 16) & 3) | ((cw >> 19) & 0x1f) << 3;
						uint32_t ns, thr;

						/* fix-aspm-tpo.py: never below what control 2 holds at start (run 26: capability 0, control 2 0x28) */
						for (int s = 0; s < 2 && (aspm & 16) == 0; s++) {
							uint32_t h = rd(base[s] + sub[s] + 12), th = ((h >> 3) & 0x1f) * scale_us[h & 3];

							if (th > tpo) {
								tpo = th;
								ctl2 = h & 0xfb;
							}
						}
						if ((aspm & 8) != 0) {
							both &= ~4u;                            /* 8: L1.1 only */
						}
						ns = (2 + 4 + cm + tpo) * 1000;
						bool ltr = (rd(base[0] + cap[0] + 0x24) & rd(base[1] + cap[1] + 0x24) & (1u << 11)) != 0;

						if (ns < 1024 * 1024) {
							thr = ((ns + 1023) / 1024) << 16 | 2u << 29;
						} else {
							thr = ((ns + 32767) / 32768) << 16 | 3u << 29;
						}
						if ((aspm & 16) != 0) {
							/* as Android: every substate both ends have, its threshold, T_POWER_ON 0 */
							both = (c0 & c1 & 0x10) != 0 ? (c0 & c1 & 0xf) : 0;
							thr = 0xdfu << 16 | 2u << 29;
							ctl2 = 0;
						}
						if (!ltr) {
							both &= ~5u;                            /* no L1.2 without latency tolerance reporting */
						}
						for (int s = 0; s < 2; s++) {
							wr(base[s] + sub[s] + 8, rd(base[s] + sub[s] + 8) & ~0xfu);
						}
						for (int s = 0; s < 2; s++) {
							wr(base[s] + sub[s] + 12, ctl2);
							wr(base[s] + sub[s] + 8, thr | (s == 0 ? cm << 8 : 0));
							if (ltr) {
								wr(base[s] + cap[s] + 0x28, (rd(base[s] + cap[s] + 0x28) & 0xffff) | 1u << 10);
							}
						}
						for (int s = 0; s < 2; s++) {
							wr(base[s] + sub[s] + 8, rd(base[s] + sub[s] + 8) | both);
						}
						aspm_say("pcie: aspm: L1 substates: enabled %#x (4 = L1.2, 8 = L1.1), common mode %u us, power-on %u us, "
						    "threshold word %#x, LTR %s\n", both, cm, tpo, thr, ltr ? "on" : "NOT on both ends");
					}
				}
				/* 1: ASPM L1, the upstream end first */
				if ((aspm & 1) != 0) {
					for (int s = 0; s < 2; s++) {
						if ((rd(base[s] + cap[s] + 0x0c) & (1u << 11)) == 0) {
							aspm_say("pcie: aspm: the %s does not report L1 support (LNKCAP %#x): set all the same\n",
							    who[s], rd(base[s] + cap[s] + 0x0c));
						}
						wr(base[s] + cap[s] + 0x10, (rd(base[s] + cap[s] + 0x10) & 0xfffc) | ((aspm & 16) != 0 ? 3 : 2));
					}
				}
				for (int s = 0; s < 2; s++) {
					aspm_say("pcie: aspm: %s after: LNKCTL/STA %#x DEVCTL2 %#x", who[s], rd(base[s] + cap[s] + 0x10),
					    rd(base[s] + cap[s] + 0x28));
					if (sub[s] != 0) {
						aspm_say(", L1 substates control 1 %#x control 2 %#x", rd(base[s] + sub[s] + 8), rd(base[s] + sub[s] + 12));
					}
					aspm_say("\n");
				}
				aspm_say("pcie: aspm: PARF_PM_CTRL %#x, link word %#x\n", rd(parf + 0x20), rd(elbi + ELBI_SYS_STTS));
			}
		}
	}

	/*
	 * boot-arg pcie_dump=1: both configuration spaces, 0 to 0x300 (the PCIe capability's link control, ASPM, MPS and
	 * MRRS, and the extended capabilities -- L1 substates among them), to set beside Android's (its sysfs "config")
	 */
	{
		uint32_t dump = 0;

		if (PE_parse_boot_argn("pcie_dump", &dump, sizeof(dump)) && dump != 0) {
			static const char *const who[2] = { "root port", "radio" };
			const vm_offset_t base[2] = { dbi, endpoint };

			for (int s = 0; s < 2; s++) {
				for (uint32_t off = 0; off < 0x300; off += 0x20) {
					hakios_say("pcie: config %s %03x: %08x %08x %08x %08x %08x %08x %08x %08x\n", who[s], off,
					    rd(base[s] + off), rd(base[s] + off + 4), rd(base[s] + off + 8), rd(base[s] + off + 12),
					    rd(base[s] + off + 16), rd(base[s] + off + 20), rd(base[s] + off + 24), rd(base[s] + off + 28));
				}
			}
		}
	}

	bar0_phys = bar;
	bar0_size = size;
	/*
	 * BAR0 mapped once and kept: the power cycle (hakios_pcie_radio_cycle) comes back here, and a new 2 MB mapping then
	 * failed with Bluetooth starting beside the Wi-Fi ("kmem_alloc(2097152) failed with 3", io_map, 2026-11-04).
	 */
	{
		static vm_offset_t mapped;
		static uint64_t mapped_phys;
		static uint32_t mapped_size;

		if (mapped == 0 || mapped_phys != bar || mapped_size != size) {
			mapped = ml_io_map((vm_offset_t)bar, size);
			mapped_phys = bar;
			mapped_size = size;
		}
		regs = mapped;
	}
	hakios_say("pcie: MHI registers: length %#x, version %#x, config %#x, channel doorbells at %#x, event doorbells at %#x\n",
	    rd(regs + 0x00), rd(regs + 0x08), rd(regs + 0x10), rd(regs + 0x18), rd(regs + 0x20));
	hakios_say("pcie: MHI: boot interface at %#x, extended boot interface at %#x, control %#x, status %#x\n",
	    rd(regs + 0x28), rd(regs + 0x2c), rd(regs + 0x38), rd(regs + 0x48));
	if (rd(regs + 0x28) < size) {
		vm_offset_t bhi = regs + rd(regs + 0x28);

		hakios_say("pcie: BHI: version %#x %#x, execution environment %#x, status %#x, serial number %#x\n",
		    rd(bhi + 0x00), rd(bhi + 0x04), rd(bhi + 0x28), rd(bhi + 0x2c), rd(bhi + 0x40));
	}
	mhi = regs;
	return true;
}

/*
 * Step 9: the radio reads our memory. Its requests reach memory through the apps SMMU (pcie@1c00000's iommu-map:
 * requester 0x100 -- bus 1, the radio -- is stream 0x1401, the root port's 0x1400; which one the controller sends
 * before its BDF-to-stream table is set is not known here, so both), where unmatched streams fault: a context
 * bank of ours (79; touch has 80) with stage-1 tables that map IOVA 0x20000000 on (inside what the tree leaves the
 * radio: 0x18000000 to 0xb0000000) to one piece of our memory and nothing else -- as hakios.synaptics.c's
 * smmu_attach() does for the touch screen's DMA, with as many last-level tables as the piece needs. Then the
 * radio's boot ROM is given the first 512 KB of its firmware (fw/amss20.bin of the RAM disk: the SBL, as ath12k
 * has MHI load it: sbl_size 512 KB) through BHI, the MHI specification's boot interface, the way Linux's
 * drivers/bus/mhi/host/boot.c does (mhi_fw_load_bhi()); the SBL running is the execution environment going from
 * 0 (the boot ROM) to 1.
 */
#define SMMU_PHYS               0x15000000UL
#define SMMU_PAGES              128             /* the context banks start 128 4 KB pages in */
/*
 * The context bank: 80, the one the touch screen's driver has proven (the last of 81). Bank 79 was not taken: the
 * next access to the SMMU after it was set up ended in an external abort (2026-10-30) -- the hypervisor's SMMU,
 * which may not give this system every bank. Touch and Wi-Fi in one run will want a second one found.
 */
#define SMMU_BANK               80
#define DMA_IOVA                0x20000000UL
#define DMA_SIZE                (8u << 20)      /* the whole firmware fits (7.3 MB), for what comes after BHI */
#define SBL_SIZE                (512u << 10)
#define BHI_IMGADDR_LOW         0x08
#define BHI_IMGADDR_HIGH        0x0c
#define BHI_IMGSIZE             0x10
#define BHI_IMGTXDB             0x18
#define BHI_INTVEC              0x20
#define BHI_EXECENV             0x28
#define BHI_STATUS              0x2c
#define BHI_ERRCODE             0x30

/*
 * Our memory, as the radio sees it from DMA_IOVA on: contiguous for the radio only (the SMMU maps it page by page;
 * no contiguous piece of even 512 KB was to be had this early, 2026-10-30), written through the kernel's own
 * mapping and its cache cleaned to memory before the radio is told (the SMMU walks and reads uncached).
 */
static uint8_t *dma_mem;

extern uint64_t kvtophys(vm_offset_t va);
extern vm_offset_t ml_io_map_wcomb(vm_offset_t phys_addr, vm_size_t size);
/* (hakios.mhi.c's: DC CIVAC line by line; flush_dcache64() is a barrier only in this kernel, __ARM_COHERENT_IO__) */
/* (12377: hakios_dcache_to_memory is cache.h's hakios_cache_flush, above) */
extern const uint8_t *hakios_image_file(const char *dir, const char *name, uint64_t *size, int *disk_out);
/* (2026-11-27) hakios.nw.c: the RAM images first, then the root (/fw, /hakios/fw) */
extern const uint8_t *hakios_nw_fw_file(const char *dir, const char *name, uint64_t *size, int *disk_out);

/* the match group a stream has (an earlier run's) or can have (the highest free one); groups if none */
static uint32_t
smmu_group(vm_offset_t smmu, uint32_t groups, uint32_t stream, uint32_t taken)
{
	for (uint32_t n = 0; n < groups; n++) {
		uint32_t smr = rd(smmu + 0x800 + 4 * n);

		if ((smr >> 31) && (smr & 0xffff) == stream) {
			return n;
		}
	}
	for (uint32_t n = groups; n-- > 6;) {
		if (n != taken && rd(smmu + 0x800 + 4 * n) == 0 && (rd(smmu + 0xc00 + 4 * n) >> 16 & 3) == 2) {
			return n;
		}
	}
	return groups;
}

static bool
step_dma(void)
{
	static const uint32_t streams[2] = { 0x1400, 0x1401 };
	vm_offset_t smmu, cb, memory = 0, tpage = 0;
	uint32_t groups, group[2], tables_size = 0x1000 * (2 + DMA_SIZE / 0x200000);
	uint64_t *table;
	uint64_t tables;
	const uint8_t *fw;
	uint64_t fw_size = 0;
	uint32_t status = 0, ee = 0;
	vm_offset_t bhi;

	if (mhi == 0) {
		hakios_say("pcie: no MHI registers (step 8)\n");
		return false;
	}
	smmu_look("in step 9, first");
	fw = hakios_nw_fw_file("fw", "amss20.bin", &fw_size, NULL);
	smmu_look("in step 9, after the firmware's file was found");
	if (fw == NULL || fw_size < SBL_SIZE) {
		hakios_say("pcie: no fw/amss20.bin in a RAM disk (the radio's firmware: work/mk-wifi-fw.sh)\n");
		return false;
	}
	hakios_say("pcie: firmware fw/amss20.bin: %llu bytes, starts %02x %02x %02x %02x\n", fw_size, fw[0], fw[1], fw[2], fw[3]);

	/*
	 * our memory, and the tables: level 1 at 0, level 2 at 0x1000, then one level 3 per 2 MB, each 4 KB table
	 * found by its own physical address (the pages under them need not be next to each other either)
	 */
	if (kmem_alloc(kernel_map, &memory, DMA_SIZE, KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS ||
	    kmem_alloc(kernel_map, &tpage, round_page(tables_size), KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) !=
	    KERN_SUCCESS) {
		hakios_say("pcie: no memory for the radio\n");
		return false;
	}
	smmu_look("in step 9, after the memory was taken");
	dma_mem = (uint8_t *)memory;
	table = (uint64_t *)tpage;
	tables = kvtophys(tpage);
	table[(DMA_IOVA >> 30) & 3] = kvtophys(tpage + 0x1000) | 3;
	for (uint32_t off = 0; off < DMA_SIZE; off += 0x1000) {
		uint64_t iova = DMA_IOVA + off;
		uint32_t l3 = off / 0x200000;

		table[0x200 + ((iova >> 21) & 0x1ff)] = kvtophys(tpage + 0x2000 + 0x1000 * l3) | 3;
		/* page, attribute 0, read/write, inner shareable, access flag */
		table[0x400 + 0x200 * l3 + ((iova >> 12) & 0x1ff)] = kvtophys(memory + off) | 3 | 1u << 6 | 3u << 8 | 1u << 10;
	}
	hakios_dcache_to_memory((const void *)tpage, round_page(tables_size));    /* (not flush_dcache64: a no-op here) */
	__asm__ volatile ("dsb sy" ::: "memory");
	smmu_look("in step 9, after the tables were written");

	/*
	 * The SMMU mapped here, where it is used: a mapping taken at the start of this step, before the memory above was
	 * allocated, answered its first read with an external abort while fresh ones read the same register at the
	 * same time (2026-10-30, three runs).
	 */
	sleep_ms(smmu_wait_ms);
	smmu = ml_io_map(SMMU_PHYS, 0x2000);
	groups = rd(smmu + 0x20) & 0xff;

	/* the match groups first, as hakios.synaptics.c's smmu_attach() picks them: before the bank is touched */
	group[0] = smmu_group(smmu, groups, streams[0], groups);
	group[1] = smmu_group(smmu, groups, streams[1], group[0]);
	if (group[0] == groups || group[1] == groups) {
		hakios_say("pcie: SMMU: no free match group\n");
		return false;
	}
	hakios_say("pcie: SMMU: groups %u and %u; bank %u before: CBAR %#x\n", group[0], group[1], SMMU_BANK,
	    rd(smmu + 0x1000 + 4 * SMMU_BANK));

	/* the bank: stage 1, stage 2 bypassed; 4 KB pages, 32-bit input, walks uncached; faults terminate */
	wr(smmu + 0x1000 + 4 * SMMU_BANK, 1u << 16 | 3u << 8 | 0xfu << 12 | (SMMU_BANK + 1));
	wr(smmu + 0x1800 + 4 * SMMU_BANK, 1);
	cb = ml_io_map(SMMU_PHYS + (SMMU_PAGES + SMMU_BANK) * 0x1000UL, 0x1000);
	wr(cb + 0x000, 0);
	wr(cb + 0x010, 7u << 15 | 2);
	wr(cb + 0x020, (uint32_t)tables);
	wr(cb + 0x024, (uint32_t)(tables >> 32));
	wr(cb + 0x030, 32 | 1u << 23);
	wr(cb + 0x038, 0x44);
	wr(cb + 0x058, 0xffffffff);
	wr(cb + 0x618, 0);
	wr(cb + 0x7f0, 0);
	for (int i = 0; i < 1000 && (rd(cb + 0x7f4) & 1); i++) {
		sleep_us(10);
	}
	wr(cb + 0x000, 1u << 0 | 1u << 1 | 1u << 2 | 1u << 5 | 1u << 6);
	for (int i = 0; i < 2; i++) {
		wr(smmu + 0xc00 + 4 * group[i], SMMU_BANK);
		wr(smmu + 0x800 + 4 * group[i], 1u << 31 | streams[i]);
		hakios_say("pcie: SMMU: stream %#x in group %u: SMR %#x, S2CR %#x\n", streams[i], group[i], rd(smmu + 0x800 + 4 * group[i]),
		    rd(smmu + 0xc00 + 4 * group[i]));
	}
	hakios_say("pcie: SMMU: bank %u: %u MB of ours at IOVA %#lx (its first page at pa %#llx), tables at %#llx; FSR %#x\n",
	    SMMU_BANK, DMA_SIZE >> 20, DMA_IOVA, kvtophys(memory), tables, rd(cb + 0x058));

	/* BHI: the SBL into our memory, out to memory; its address, size and a session id; then the status */
	memcpy(dma_mem, fw, SBL_SIZE);
	hakios_dcache_to_memory((const void *)memory, SBL_SIZE);
	__asm__ volatile ("dsb sy" ::: "memory");
	bhi = mhi + rd(mhi + 0x28);
	wr(bhi + BHI_INTVEC, 0);
	wr(bhi + BHI_STATUS, 0);
	wr(bhi + BHI_IMGADDR_HIGH, 0);
	wr(bhi + BHI_IMGADDR_LOW, (uint32_t)DMA_IOVA);
	wr(bhi + BHI_IMGSIZE, SBL_SIZE);
	hakios_say("pcie: BHI: the SBL (%u KB) asked for; execution environment %#x\n", SBL_SIZE >> 10, rd(bhi + BHI_EXECENV));
	wr(bhi + BHI_IMGTXDB, 0x2a17c0de & 0x3fffffff);
	for (int i = 0; i < 300; i++) {
		sleep_ms(10);
		status = rd(bhi + BHI_STATUS) >> 30;
		ee = rd(bhi + BHI_EXECENV);
		if (status != 0 && ee != 0) {
			break;
		}
	}
	hakios_say("pcie: BHI: status %u (%s), execution environment %#x (%s), error code %#x; MHI status %#x; SMMU FSR %#x FAR %#x%08x\n",
	    status, status == 2 ? "SUCCESS" : status == 3 ? "ERROR" : "none", ee, ee == 0 ? "boot ROM" : ee == 1 ? "SBL" :
	    ee == 2 ? "mission mode" : "other", rd(bhi + BHI_ERRCODE), rd(mhi + 0x48), rd(cb + 0x058), rd(cb + 0x064), rd(cb + 0x060));
	return status == 2;
}

static void
map_registers(void)
{
	if (gcc != 0) {
		return;
	}
	gcc = ml_io_map(GCC_PHYS, GCC_SIZE);
	tlmm = ml_io_map(TLMM_PHYS, TLMM_SIZE);
	rsc = ml_io_map(RSC_PHYS, RSC_SIZE);
	cmd_db = ml_io_map(CMD_DB_PHYS, CMD_DB_SIZE);
	parf = ml_io_map(PARF_PHYS, 0x3000);
	phy = ml_io_map(PHY_PHYS, 0x2000);
	dbi = ml_io_map((vm_offset_t)DBI_PHYS, 0x1000);
	elbi = ml_io_map((vm_offset_t)ELBI_PHYS & ~0xfffUL, 0x1000) + (ELBI_PHYS & 0xfff);
	iatu = ml_io_map((vm_offset_t)IATU_PHYS, 0x1000);
}

/* ---- for the Wi-Fi driver (bsd/dev/hakios.lx.c: ath12k's object, with boot-arg peach=1) -------------------- */

/*
 * The radio's memory as the driver asks for it: pages of ours mapped one after another from IOVA RADIO_IOVA on in
 * bank 80's tables (level 1 and 2 at the start, a level 3 table for each 2 MB, made as the mapping grows), cached:
 * PCIe 0 is dma-coherent (its node in the device tree), so the radio's reads and writes snoop the processors'
 * caches and the memory is mapped write-back, inner shareable; the SMMU's walks are coherent as well (apps-smmu
 * is dma-coherent too).
 */
#define RADIO_IOVA              0x20000000UL    /* inside what the tree leaves the radio: 0x18000000 to 0xb0000000 */
#define RADIO_IOVA_SIZE         (256u << 20)
#define RADIO_L3_TABLES         (RADIO_IOVA_SIZE / 0x200000)

static uint64_t *radio_l1, *radio_l2, *radio_l3[RADIO_L3_TABLES];
static vm_offset_t radio_cb;
static uint64_t radio_next = RADIO_IOVA;
static bool radio_up;

/*
 * Touch's bank shared (2026-11-07): the system gives this kernel one usable bank (80; 79 aborted), and the touch screen's driver
 * (hakios.synaptics.c, syna=3) takes it at boot. The radio taking it over too left its own firmware download faulting in an iOS boot
 * (BHI "Image transfer failed", error 0xef120700 = the chip's read of IOVA 0x21180000 unmapped) and would leave touch dead. Shared,
 * as the speakers share it (hakios_touch_smmu_share): the radio's 2 MB level-3 tables go into slots of touch's level-2 table
 * (IOVA 0x20000000 on: slots 256..383; touch has slot 0, the speakers 128); the bank's registers stay touch's, but for memory
 * attribute 1 (write-back, 0xff) that the radio's pages use (touch's use attribute 0, uncached). Without touch: the radio's own bank.
 */
extern bool hakios_touch_smmu_share(uint64_t iova, uint64_t l3, uint32_t *bank);
static bool radio_shared;
static uint32_t radio_bank = SMMU_BANK;

static uint64_t *
table_page(void)
{
	vm_offset_t page = 0;

	if (kmem_alloc(kernel_map, &page, 0x1000 > PAGE_SIZE ? 0x1000 : PAGE_SIZE, KMA_KOBJECT | KMA_ZERO | KMA_DATA,
	    VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		return NULL;
	}
	return (uint64_t *)page;
}

/*
 * Which stream the radio's reads and writes carry to the SMMU: PARF's BDF-to-SID table, as pci-msm.c's
 * msm_pcie_config_sid() fills it from the tree's iommu-map (bus 0 -> 0x1400, the radio at 01:00.0 -> 0x1401, less
 * qcom,smmu-sid-base 0x1400): entry crc8(BDF, big-endian; x^8+x^2+x+1, MSB first) holds BDF << 16 | SID << 8 | next,
 * a collision chained through next; translation on (bit 0 of the config register is its bypass).
 */
#define PARF_BDF_TO_SID_TABLE   0x2000
#define PARF_BDF_TO_SID_CFG     0x2c00

static uint8_t
bdf_hash(uint16_t bdf)
{
	uint8_t bytes[2] = { (uint8_t)(bdf >> 8), (uint8_t)bdf }, crc = 0;

	for (int i = 0; i < 2; i++) {
		crc ^= bytes[i];
		for (int b = 0; b < 8; b++) {
			crc = (crc & 0x80) ? (uint8_t)((crc << 1) ^ 0x07) : (uint8_t)(crc << 1);
		}
	}
	return crc;
}

static void
config_sid(void)
{
	static const uint16_t bdfs[2] = { 0x000, 0x100 }, sids[2] = { 0, 1 };

	hakios_say("pcie: BDF to SID: config %#x before\n", rd(parf + PARF_BDF_TO_SID_CFG));
	wr(parf + PARF_BDF_TO_SID_CFG, rd(parf + PARF_BDF_TO_SID_CFG) & ~1u);
	for (uint32_t i = 0; i < 256; i++) {
		wr(parf + PARF_BDF_TO_SID_TABLE + 4 * i, 0);
	}
	for (int i = 0; i < 2; i++) {
		uint8_t hash = bdf_hash(bdfs[i]);
		uint32_t val;

		while ((val = rd(parf + PARF_BDF_TO_SID_TABLE + 4 * hash)) != 0) {
			uint8_t at = hash++;

			if ((val & 0xff) == 0) {
				wr(parf + PARF_BDF_TO_SID_TABLE + 4 * at, val | hash);
			}
		}
		wr(parf + PARF_BDF_TO_SID_TABLE + 4 * hash, (uint32_t)bdfs[i] << 16 | (uint32_t)sids[i] << 8);
		hakios_say("pcie: BDF to SID: %02x:%02x.%x -> SID %#x at entry %u\n", bdfs[i] >> 8, (bdfs[i] >> 3) & 0x1f,
		    bdfs[i] & 7, 0x1400 + sids[i], hash);
	}
}

static vm_offset_t radio_smmu_global;
/* (2026-12-05) boot-arg pcie_radio_attr=N: the MAIR attribute byte of the radio's pages (0xff write-back; 0x44 non-cacheable,
 * as the CPU maps them with nw_uncached=1) */
static uint32_t
radio_attr(void)
{
	uint32_t a = 0xff;

	PE_parse_boot_argn("pcie_radio_attr", &a, sizeof(a));
	aspm_say("pcie: SMMU: the radio's memory attribute %#x (pcie_radio_attr)\n", a & 0xff);
	return a & 0xff;
}
static bool
radio_smmu(void)
{
	static const uint32_t streams[2] = { 0x1400, 0x1401 };
	vm_offset_t smmu = ml_io_map(SMMU_PHYS, 0x2000), cb;
	uint32_t groups = rd(smmu + 0x20) & 0xff, group[2];

	radio_smmu_global = smmu;	/* (12-05) for hakios_pcie_smmu_global */
	uint64_t tables;

	config_sid();

	group[0] = smmu_group(smmu, groups, streams[0], groups);
	group[1] = smmu_group(smmu, groups, streams[1], group[0]);
	if (group[0] == groups || group[1] == groups) {
		hakios_say("pcie: SMMU: no free match group\n");
		return false;
	}
	/* touch's bank, if the touch screen has it: the radio's first 2 MB table into it (see radio_shared) */
	if ((radio_l3[0] = table_page()) == NULL) {
		return false;
	}
	hakios_dcache_to_memory((const void *)radio_l3[0], 0x1000);
	if (hakios_touch_smmu_share(RADIO_IOVA, kvtophys((vm_offset_t)radio_l3[0]), &radio_bank)) {
		radio_shared = true;
		cb = ml_io_map(SMMU_PHYS + (SMMU_PAGES + radio_bank) * 0x1000UL, 0x1000);
		wr(cb + 0x038, (rd(cb + 0x038) & ~0xff00u) | (radio_attr() << 8));  /* MAIR0 attribute 1: 0xff write-back (pcie_radio_attr) */
		wr(cb + 0x618, 0);
		wr(cb + 0x7f0, 0);
		for (int i = 0; i < 1000 && (rd(cb + 0x7f4) & 1); i++) {
			sleep_us(10);
		}
		for (int i = 0; i < 2; i++) {
			wr(smmu + 0xc00 + 4 * group[i], radio_bank);
			wr(smmu + 0x800 + 4 * group[i], 1u << 31 | streams[i]);
		}
		radio_cb = cb;
		hakios_say("pcie: SMMU: streams 0x1400 and 0x1401 to bank %u SHARED with the touch screen (groups %u, %u), MAIR0 %#x: the "
		    "radio's memory from IOVA %#lx\n", radio_bank, group[0], group[1], rd(cb + 0x038), RADIO_IOVA);
		return true;
	}
	radio_l1 = table_page();
	radio_l2 = table_page();
	if (radio_l1 == NULL || radio_l2 == NULL) {
		return false;
	}
	radio_l1[(RADIO_IOVA >> 30) & 3] = kvtophys((vm_offset_t)radio_l2) | 3;
	radio_l2[(RADIO_IOVA >> 21) & 0x1ff] = kvtophys((vm_offset_t)radio_l3[0]) | 3;
	tables = kvtophys((vm_offset_t)radio_l1);
	/* stage 1, stage 2 bypassed; 4 KB pages, 32-bit input; walks write-back inner shareable; faults terminate */
	wr(smmu + 0x1000 + 4 * SMMU_BANK, 1u << 16 | 3u << 8 | 0xfu << 12 | (SMMU_BANK + 1));
	wr(smmu + 0x1800 + 4 * SMMU_BANK, 1);
	cb = ml_io_map(SMMU_PHYS + (SMMU_PAGES + SMMU_BANK) * 0x1000UL, 0x1000);
	wr(cb + 0x000, 0);
	wr(cb + 0x010, 7u << 15 | 2);
	wr(cb + 0x020, (uint32_t)tables);
	wr(cb + 0x024, (uint32_t)(tables >> 32));
	wr(cb + 0x030, 32 | 1u << 8 | 1u << 10 | 3u << 12 | 1u << 23);
	wr(cb + 0x038, radio_attr());           /* attribute 0: 0xff normal write-back (pcie_radio_attr) */
	wr(cb + 0x058, 0xffffffff);
	wr(cb + 0x618, 0);
	wr(cb + 0x7f0, 0);
	for (int i = 0; i < 1000 && (rd(cb + 0x7f4) & 1); i++) {
		sleep_us(10);
	}
	wr(cb + 0x000, 1u << 0 | 1u << 1 | 1u << 2 | 1u << 5 | 1u << 6);
	for (int i = 0; i < 2; i++) {
		wr(smmu + 0xc00 + 4 * group[i], SMMU_BANK);
		wr(smmu + 0x800 + 4 * group[i], 1u << 31 | streams[i]);
	}
	radio_cb = cb;
	hakios_say("pcie: SMMU: streams 0x1400 and 0x1401 to bank %u (groups %u, %u): the radio's memory from IOVA %#lx\n",
	    SMMU_BANK, group[0], group[1], RADIO_IOVA);
	return true;
}

/* where the radio sees [va, va + size) of ours, which is whole pages: mapped from the next free IOVA; 0 if no room */
uint64_t
hakios_pcie_dma_map(vm_offset_t va, uint64_t size)
{
	uint64_t iova = radio_next, align = 0x1000;
	static uint32_t min_align;

	/* (2026-12-05) boot-arg pcie_dmaalign=N: every mapping aligned to at least N bytes (power of two, 4 KB..2 MB) */
	if (min_align == 0) {
		uint32_t want = 0x1000;

		PE_parse_boot_argn("pcie_dmaalign", &want, sizeof(want));
		min_align = want >= 0x1000 && want <= 0x200000 && (want & (want - 1)) == 0 ? want : 0x1000;
	}
	align = min_align;

	/*
	 * Aligned to its own size (the next power of two, up to 2 MB), as Linux's IOVA allocator gives a device its
	 * coherent buffers: the SBL's 512 KB at a 512 KB boundary. Ours was at 0x20198000 (32 KB-aligned) and the radio's
	 * boot ROM copied ~6 KB of the SBL's code from it before it refused the image (2026-10-31).
	 */
	while (align < size && align < 0x200000) {
		align <<= 1;
	}
	iova = (iova + align - 1) & ~(align - 1);
	if (radio_cb == 0 || size == 0 || iova + size > RADIO_IOVA + RADIO_IOVA_SIZE) {
		return 0;
	}
	for (uint64_t off = 0; off < size; off += 0x1000) {
		uint64_t at = iova + off;
		uint32_t l3 = (uint32_t)((at - RADIO_IOVA) / 0x200000);

		if (radio_l3[l3] == NULL) {
			if ((radio_l3[l3] = table_page()) == NULL) {
				return 0;
			}
			if (radio_shared) {
				uint32_t bank;

				hakios_dcache_to_memory((const void *)radio_l3[l3], 0x1000);
				if (!hakios_touch_smmu_share(at & ~0x1fffffULL, kvtophys((vm_offset_t)radio_l3[l3]), &bank)) {
					return 0;
				}
			} else {
				radio_l2[(at >> 21) & 0x1ff] = kvtophys((vm_offset_t)radio_l3[l3]) | 3;
			}
		}
		/*
		 * page, read/write, inner shareable, access flag; attribute 0 of our own bank (write-back) or attribute 1 of touch's
		 * shared one (write-back there, attribute 0 being touch's uncached)
		 */
		radio_l3[l3][(at >> 12) & 0x1ff] = kvtophys(va + off) | 3 | (radio_shared ? 1u << 2 : 0) | 1u << 6 | 3u << 8 | 1u << 10;
	}
	/*
	 * the tables out to memory too: the radio's side does not see the processor's caches in practice (its SBL came
	 * through for ~6 KB, then zeros, 2026-10-31), whatever the walk attributes say
	 */
	if (!radio_shared) {
		hakios_dcache_to_memory((const void *)radio_l1, 0x1000);
		hakios_dcache_to_memory((const void *)radio_l2, 0x1000);
	}
	for (uint64_t off = 0; off < size; off += 0x200000) {
		uint32_t l3 = (uint32_t)((iova + off - RADIO_IOVA) / 0x200000);

		hakios_dcache_to_memory((const void *)radio_l3[l3], 0x1000);
	}
	hakios_dcache_to_memory((const void *)radio_l3[(uint32_t)((iova + size - 1 - RADIO_IOVA) / 0x200000)], 0x1000);
	__asm__ volatile ("dsb sy" ::: "memory");
	wr(radio_cb + 0x618, 0);
	wr(radio_cb + 0x7f0, 0);
	for (int i = 0; i < 1000 && (rd(radio_cb + 0x7f4) & 1); i++) {
		sleep_us(1);
	}
	radio_next = iova + ((size + 0xfff) & ~0xfffULL);
	return iova;
}

/*
 * What the SMMU itself makes of an IOVA, by its address translation operation (ATS1PR at 0x800, ATSR 0x8f0, PAR 0x50
 * of the bank): the physical address (with PAR's low attribute bits), or ~0 if it faulted or never answered
 */
uint64_t
hakios_pcie_dma_translate(uint64_t iova)
{
	uint64_t par;

	if (radio_cb == 0) {
		return ~0ULL;
	}
	wr(radio_cb + 0x800, (uint32_t)(iova & ~0xfffULL));
	wr(radio_cb + 0x804, (uint32_t)(iova >> 32));
	for (int i = 0; i < 1000 && (rd(radio_cb + 0x8f0) & 1); i++) {
		sleep_us(1);
	}
	par = (uint64_t)rd(radio_cb + 0x54) << 32 | rd(radio_cb + 0x50);
	return (par & 1) ? ~0ULL : par;
}

/* the SMMU's record of the radio's last fault, for the driver's log */
void
hakios_pcie_dma_faults(uint32_t *fsr, uint64_t *far)
{
	*fsr = radio_cb ? rd(radio_cb + 0x058) : 0;
	*far = radio_cb ? ((uint64_t)rd(radio_cb + 0x064) << 32 | rd(radio_cb + 0x060)) : 0;
}

/*
 * (2026-12-04) the same record with its syndrome (FSYNR0 at 0x068), read only -- the bank may be the touch screen's, shared:
 * nothing is cleared. FSR bits 1-8 / 30 / 31 are faults (bits 9-10 only the descriptor format).
 */
/* (12-05) the SMMU's global fault record: sGFSR, sGFAR, sGFSYNR0, sGFSYNR1 (stream ID) */
void hakios_pcie_smmu_global(uint32_t *gfsr, uint64_t *gfar, uint32_t *syn0, uint32_t *syn1);
void
hakios_pcie_smmu_global(uint32_t *gfsr, uint64_t *gfar, uint32_t *syn0, uint32_t *syn1)
{
	vm_offset_t g = radio_smmu_global;

	*gfsr = g ? rd(g + 0x48) : 0;
	*gfar = g ? ((uint64_t)rd(g + 0x44) << 32 | rd(g + 0x40)) : 0;
	*syn0 = g ? rd(g + 0x50) : 0;
	*syn1 = g ? rd(g + 0x54) : 0;
}

void hakios_pcie_dma_fault_record(uint32_t *fsr, uint64_t *far, uint32_t *fsynr0);
void
hakios_pcie_dma_fault_record(uint32_t *fsr, uint64_t *far, uint32_t *fsynr0)
{
	hakios_pcie_dma_faults(fsr, far);
	*fsynr0 = radio_cb ? rd(radio_cb + 0x068) : 0;
}

/* the radio powered and its link up, its BAR0 placed and its DMA mapped: steps 2 to 8 without their pauses */
bool
hakios_pcie_radio_start(void)
{
	static bool (*const steps[])(void) = {
		step_radio_on, step_power_domains, step_clocks, step_phy, step_link, step_config, step_bar,
	};

	if (radio_up) {
		return true;
	}
	map_registers();
	pause_ms = 0;
	for (unsigned i = 0; i < sizeof(steps) / sizeof(steps[0]); i++) {
		if (!steps[i]()) {
			hakios_say("pcie: the radio does not come up (step %u)\n", i + 2);
			return false;
		}
	}
	if (!radio_smmu()) {
		return false;
	}
	radio_up = true;
	return true;
}

/*
 * The radio power-cycled and its link trained again, as the new Wi-Fi runtime's restart does it (the port of github.com/
 * superboyyy/hakios-arm64e-dada: bus mastering off, a moment, WLAN_EN low and high, the link): the same steps as
 * hakios_pcie_radio_start, but not the SMMU bank (its tables hold what the runtime has mapped, and stay), only the
 * controller's BDF-to-SID table, which the controller's reset takes.
 */
bool
hakios_pcie_radio_cycle(void)
{
	static bool (*const steps[])(void) = {
		step_radio_on, step_power_domains, step_clocks, step_phy, step_link, step_config, step_bar,
	};
	uint32_t command = hakios_pcie_config_read(0x04, 2);

	if (!radio_up) {
		return false;
	}
	if (command != 0xffff) {
		hakios_pcie_config_write(0x04, 2, command & ~4u);
		sleep_ms(10);
	}
	hakios_say("pcie: the radio is power-cycled (bus mastering off %#x -> %#x)\n", command, command & ~4u);
	pause_ms = 0;
	radio_cycling = true;
	for (unsigned i = 0; i < sizeof(steps) / sizeof(steps[0]); i++) {
		if (!steps[i]()) {
			radio_cycling = false;
			hakios_say("pcie: the radio does not come back after the power cycle (step %u)\n", i + 2);
			return false;
		}
	}
	radio_cycling = false;
	config_sid();
	hakios_say("pcie: the radio is back\n");
	return true;
}

/*
 * (12377, 2026-11-25) On the way back to the loader (arch/arm64/kernel/loader_return.c: the other processors stopped, interrupts
 * off): the radio in PCIe reset and off -- left running it goes on writing its rings and receive buffers through an SMMU bank
 * whose tables and pages are about to be somebody else's memory (the next image's). Two pins; nothing is voted.
 */
void
hakios_peach_quiesce(void)
{
	if (!radio_up) {
		return;
	}
	gpio_output(PIN_PERST, false);
	gpio_output(PIN_WLAN_EN, false);
	hakios_say("pcie: the radio is in reset and off (PERST# and WLAN_EN low)\n");
}

/* for hakios.nw.c's WAKE# answer (2026-11-10): the radio up, not in a power cycle, and the link trained */
bool
hakios_pcie_link_ready(void)
{
	return radio_up && !radio_cycling && elbi != 0 && (rd(elbi + ELBI_SYS_STTS) & (1u << 10)) != 0;
}

/*
 * (popsicle 2026-11-27, Wi-Fi agent) for hakios.nw.c's nw_bw=4: the link moved to the speed (Gen 1-3) and width (1 or 2 lanes)
 * the chip asks for in an MHI BW_REQ, as pci-msm's msm_pcie_set_link_bandwidth does it: the width as the root port's
 * LINK_CAPABLE (PORT_LINK_CTRL 0x710 [21:16]: 1 = x1, 3 = x2) and GEN2_CTRL's lanes [12:8] (+ PARF's width upscaling to go up),
 * the speed as LNKCTL2's target (DBI read-only bits opened), then a retrain (LNKCTL bit 5) waited for by the link bandwidth
 * management status (LNKSTA bit 14) and training done, 100 ms at most. Should the speed not follow: GEN2_CTRL's directed speed
 * change (bit 17); the width not: DesignWare's directed width change (MULTI_LANE_CTRL 0x8c0: target [5:0], bit 6). The chip
 * trains again at the new LINK_CAPABLE after a power cycle (Android: "Default PCI link speed is 0x1, width 0x1" after the
 * calibration). Boot-arg nw_bw_gen=N: nothing faster than Gen N is made (default 3). 0 when the link is up at that speed/width.
 */
#define DBI_PORT_LINK_CTRL      0x710
#define DBI_MULTI_LANE_CTRL     0x8c0
int hakios_pcie_set_link(uint32_t speed, uint32_t width, uint32_t *status_out);

static bool
link_retrain(void)
{
	wr(dbi + DBI_LINK_CTRL_STATUS, (rd(dbi + DBI_LINK_CTRL_STATUS) & 0xffffu) | 1u << 30);  /* LBMS cleared (write 1) */
	wr(dbi + DBI_LINK_CTRL_STATUS, (rd(dbi + DBI_LINK_CTRL_STATUS) & 0xffffu) | 1u << 5);   /* retrain */
	for (int i = 0; i < 100; i++) {
		uint32_t st;

		sleep_ms(1);
		st = rd(dbi + DBI_LINK_CTRL_STATUS);
		if ((st & (1u << 27)) == 0 && (st & (1u << 30)) != 0 && (rd(elbi + ELBI_SYS_STTS) & 0x400) != 0) {
			return true;
		}
	}
	return false;
}

static bool
link_wait_for(uint32_t mask_shift, uint32_t mask, uint32_t want)
{
	for (int i = 0; i < 100; i++) {
		sleep_ms(1);
		if ((rd(dbi + DBI_LINK_CTRL_STATUS) >> mask_shift & mask) == want && (rd(elbi + ELBI_SYS_STTS) & 0x400) != 0) {
			return true;
		}
	}
	return false;
}

uint32_t hakios_pcie_config_read(uint32_t offset, uint32_t size);
int
hakios_pcie_set_link(uint32_t speed, uint32_t width, uint32_t *status_out)
{
	uint32_t st, max_gen = 3, cur_speed, cur_width;
	uint32_t upep = 1, ep_lc = 0, rc_lc = 0;	/* build-gen2b.sh */
	bool up = false;

	*status_out = 0;
	PE_parse_boot_argn("nw_bw_gen", &max_gen, sizeof(max_gen));
	if (!hakios_pcie_link_ready() || dbi == 0 || parf == 0 || speed < 1 || speed > 3 || speed > max_gen ||
	    (width != 1 && width != 2)) {
		*status_out = dbi != 0 && elbi != 0 ? rd(dbi + DBI_LINK_CTRL_STATUS) : 0;
		return -1;
	}
	st = rd(dbi + DBI_LINK_CTRL_STATUS);
	cur_speed = st >> 16 & 0xf;
	cur_width = st >> 20 & 0x3f;
	if (cur_speed == speed && cur_width == width) {
		*status_out = st;
		return 0;
	}
	if (width != cur_width) {
		wr(dbi + DBI_PORT_LINK_CTRL, (rd(dbi + DBI_PORT_LINK_CTRL) & ~(0x3fu << 16)) | (width == 1 ? 1u : 3u) << 16);
		wr(dbi + DBI_GEN3_GEN2_CTRL, (rd(dbi + DBI_GEN3_GEN2_CTRL) & ~0x1f00u) | width << 8);
		if (width > cur_width) {
			wr(parf + PARF_CFG_BITS_3, rd(parf + PARF_CFG_BITS_3) | 1u << 8);
		}
	}
	if (speed != cur_speed) {
		wr(dbi + DBI_MISC_CONTROL, rd(dbi + DBI_MISC_CONTROL) | 1);
		wr(dbi + DBI_LINK_CTRL2, (rd(dbi + DBI_LINK_CTRL2) & ~0xfu) | speed);
		wr(dbi + DBI_MISC_CONTROL, rd(dbi + DBI_MISC_CONTROL) & ~1u);
	}
	PE_parse_boot_argn("pcie_upep", &upep, sizeof(upep));
	if (speed > cur_speed && upep) {	/* (2026-12-06, build-gen2b.sh) the radio's own target speed up, ASPM off meanwhile (Android) */
		uint32_t ep_lc2 = hakios_pcie_config_read(0xa0, 2), ep_cap = hakios_pcie_config_read(0x7c, 4);

		up = true;
		ep_lc = hakios_pcie_config_read(0x80, 2);
		rc_lc = rd(dbi + DBI_LINK_CTRL_STATUS) & 0xffffu;
		hakios_pcie_config_write(0x80, 2, ep_lc & ~3u);
		wr(dbi + DBI_LINK_CTRL_STATUS, rc_lc & ~3u);
		hakios_pcie_config_write(0xa0, 2, (ep_lc2 & ~0xfu) | speed);
		hakios_say("pcie: up: radio LNKCAP %#x LNKCTL %#x LNKCTL2 %#x -> %#x; root LNKCTL %#x LNKCTL2 %#x; ASPM off for the retrain\n",
		    ep_cap, ep_lc, ep_lc2, hakios_pcie_config_read(0xa0, 2), rc_lc, rd(dbi + DBI_LINK_CTRL2));
	}
	(void)link_retrain();
	st = rd(dbi + DBI_LINK_CTRL_STATUS);
	if ((st >> 16 & 0xf) != speed) {
		wr(dbi + DBI_GEN3_GEN2_CTRL, rd(dbi + DBI_GEN3_GEN2_CTRL) & ~(1u << 17));
		wr(dbi + DBI_GEN3_GEN2_CTRL, rd(dbi + DBI_GEN3_GEN2_CTRL) | 1u << 17);
		(void)link_wait_for(16, 0xf, speed);
	}
	st = rd(dbi + DBI_LINK_CTRL_STATUS);
	if ((st >> 20 & 0x3f) != width) {
		wr(dbi + DBI_MULTI_LANE_CTRL, (rd(dbi + DBI_MULTI_LANE_CTRL) & ~0x7fu) | width | 1u << 6);
		(void)link_wait_for(20, 0x3f, width);
		wr(dbi + DBI_MULTI_LANE_CTRL, rd(dbi + DBI_MULTI_LANE_CTRL) & ~(1u << 6));
	}
	if (up) {
		st = rd(dbi + DBI_LINK_CTRL_STATUS);
		hakios_say("pcie: up: after: root LNKSTA %#x, radio LNKSTA %#x LNKCTL2 %#x; ASPM back (root %#x, radio %#x)\n",
		    st, hakios_pcie_config_read(0x82, 2), hakios_pcie_config_read(0xa0, 2), rc_lc & 3u, ep_lc & 3u);
		wr(dbi + DBI_LINK_CTRL_STATUS, (rd(dbi + DBI_LINK_CTRL_STATUS) & 0xffffu & ~3u) | (rc_lc & 3u));
		hakios_pcie_config_write(0x80, 2, (hakios_pcie_config_read(0x80, 2) & ~3u) | (ep_lc & 3u));
	}
	st = rd(dbi + DBI_LINK_CTRL_STATUS);
	*status_out = st;
	return (rd(elbi + ELBI_SYS_STTS) & 0x400) != 0 && (st >> 16 & 0xf) == speed && (st >> 20 & 0x3f) == width ? 0 : -1;
}

/*
 * for hakios.nw.c's link dump (work/wifi-scripts/add-aspm-android.py): PARF PM_STTS, PM_STTS_1, the counters of time
 * in L0s / L1 / L1 substate 1 / L1 substate 2, CLKREQ override, pin 103's configuration and level -- read live
 */
bool hakios_pcie_pm_words(uint32_t w[9]);
bool
hakios_pcie_pm_words(uint32_t w[9])
{
	if (parf == 0 || tlmm == 0) {
		return false;
	}
	w[0] = rd(parf + 0x24);
	w[1] = rd(parf + 0x28);
	w[2] = rd(parf + 0xc10);
	w[3] = rd(parf + 0xc0c);
	w[4] = rd(parf + 0xc84);
	w[5] = rd(parf + 0xc88);
	w[6] = rd(parf + 0x2b0);
	w[7] = rd(GPIO_CFG(PIN_CLKREQ));
	w[8] = rd(GPIO_IO(PIN_CLKREQ)) & 1;
	return true;
}

/* for hakios.nw.c's link watch (2026-11-12): the controller's link status words; false while the radio is down */
bool hakios_pcie_link_words(uint32_t *elbi_status, uint32_t *link_control_status);
bool
hakios_pcie_link_words(uint32_t *elbi_status, uint32_t *link_control_status)
{
	if (!radio_up || radio_cycling || elbi == 0 || dbi == 0) {
		return false;
	}
	*elbi_status = rd(elbi + ELBI_SYS_STTS);
	*link_control_status = rd(dbi + DBI_LINK_CTRL_STATUS);
	return true;
}

void
hakios_pcie_bar0(uint64_t *physical, uint64_t *size)
{
	*physical = bar0_phys;
	*size = bar0_size;
}

/* the radio's configuration space: 1, 2 or 4 bytes at offset (aligned to their size) */
uint32_t
hakios_pcie_config_read(uint32_t offset, uint32_t size)
{
	uint32_t word;

	if (endpoint == 0 || offset >= 0x1000) {
		return 0xffffffff;
	}
	word = rd(endpoint + (offset & ~3u));
	return size == 4 ? word : (word >> (8 * (offset & 3))) & (size == 2 ? 0xffff : 0xff);
}

void
hakios_pcie_config_write(uint32_t offset, uint32_t size, uint32_t value)
{
	uint32_t shift = 8 * (offset & 3), mask, word;

	if (endpoint == 0 || offset >= 0x1000) {
		return;
	}
	if (size == 4) {
		wr(endpoint + offset, value);
		return;
	}
	mask = (size == 2 ? 0xffffu : 0xffu) << shift;
	word = rd(endpoint + (offset & ~3u));
	wr(endpoint + (offset & ~3u), (word & ~mask) | ((value << shift) & mask));
}

/*
 * Step 10, a test of bsd/dev/hakios.mhi.c without the driver: the radio reset as ath12k's pci.c resets it before it
 * starts MHI (ath12k_pci_sw_reset(ab, true): its link's LTSSM and a hot reset, the interrupts the hot reset left
 * cleared, the fuses' blow voltage off, its boot interface's vector registers cleared, the warm-boot entry the
 * radio's Q6 would take cleared, the whole SoC of the radio reset by PCIE_SOC_GLOBAL_RESET's bit 0 held for 10 ms,
 * MHI's control reset), then booted through MHI to its mission mode and its IPC router's channels. Registers past
 * the first 512 KB of BAR0 are reached through its window: WCN7860's (QCC2072's) window register at 0x3278 selects
 * which 512 KB of the radio's address space BAR0 + 0x80000 shows.
 */
#define PCIE_SOC_GLOBAL_RESET   0x3008
#define PCIE_TXVECDB            0x360
#define PCIE_TXVECSTATUS        0x368
#define PCIE_RXVECDB            0x394
#define PCIE_RXVECSTATUS        0x39c
#define WINDOW_REG              0x3278
#define WINDOW_START            0x80000u
#define PCIE_PARF_LTSSM         0x1e081b0
#define PARF_LTSSM_VALUE        0x111
#define GCC_PCIE_HOT_RST        0x1e65304               /* hal_qcc2072.c */
#define PCIE_INT_ALL_CLEAR      0x1e08228
#define WLAON_QFPROM_PWR_CTRL   0x1f8031c
#define QFPROM_VDD4BLOW         0x4
#define Q6_COOKIE               0x1f80500
#define WLAON_WARM_SW_ENTRY     0x1f80504
#define WLAON_SOC_RESET_CAUSE   0x1f8060c
#define TCSR_SOC_HW_VERSION     0x1b00000

extern int lx_os_mhi_power_up(const char *firmware, unsigned long sbl_size, unsigned long seg_len);

static vm_offset_t
windowed(uint32_t offset)
{
	wr(mhi + WINDOW_REG, 0x40000000u | ((offset >> 19) & 0x3f));
	(void)rd(mhi + WINDOW_REG);
	return mhi + (WINDOW_START + (offset & 0x7ffffu));
}

static uint32_t
wrd(uint32_t offset)
{
	return rd(windowed(offset));
}

static void
wwr(uint32_t offset, uint32_t value)
{
	wr(windowed(offset), value);
}

/* a word of the radio's own address space, through BAR0's window (for hakios.mhi.c's look at what its boot ROM loaded) */
uint32_t
hakios_pcie_radio_read(uint32_t offset)
{
	return mhi != 0 ? wrd(offset) : 0xffffffffu;
}

/* ... and count words of it (offset 4-aligned) into out: the window set once per 512 KB, not per word */
void
hakios_pcie_radio_read_block(uint32_t offset, uint32_t *out, uint32_t count)
{
	uint32_t window = ~0u;
	vm_offset_t base = 0;

	for (uint32_t i = 0; i < count; i++, offset += 4) {
		if (mhi == 0) {
			out[i] = 0xffffffffu;
			continue;
		}
		if ((offset >> 19) != window) {
			window = offset >> 19;
			base = windowed(offset & ~0x7ffffu);
		}
		out[i] = rd(base + (offset & 0x7ffffu));
	}
}

static void
radio_reset(void)
{
	uint32_t v;

	hakios_say("pcie: the radio: SoC version %#x, LTSSM %#x, hot reset %#x, fuse power %#x, cookie %#x, warm entry %#x\n",
	    wrd(TCSR_SOC_HW_VERSION), wrd(PCIE_PARF_LTSSM), wrd(GCC_PCIE_HOT_RST), wrd(WLAON_QFPROM_PWR_CTRL),
	    wrd(Q6_COOKIE), wrd(WLAON_WARM_SW_ENTRY));
	/* ath12k_pci_enable_ltssm() */
	for (int i = 0; (v = wrd(PCIE_PARF_LTSSM)) != PARF_LTSSM_VALUE && i < 5; i++) {
		if (v == 0xffffffffu) {
			sleep_ms(5);
		}
		wwr(PCIE_PARF_LTSSM, PARF_LTSSM_VALUE);
	}
	if ((v = wrd(GCC_PCIE_HOT_RST)) != 0xffffffffu) {      /* not there on this radio, it seems */
		wwr(GCC_PCIE_HOT_RST, v | 0x10);
		sleep_ms(5);
	}
	/* ath12k_pci_clear_all_intrs(), ath12k_pci_set_wlaon_pwr_ctrl() */
	wwr(PCIE_INT_ALL_CLEAR, 0xffffffffu);
	wwr(WLAON_QFPROM_PWR_CTRL, wrd(WLAON_QFPROM_PWR_CTRL) & ~QFPROM_VDD4BLOW);
	/* ath12k_mhi_clear_vector() */
	wr(mhi + PCIE_TXVECDB, 0);
	wr(mhi + PCIE_TXVECSTATUS, 0);
	wr(mhi + PCIE_RXVECDB, 0);
	wr(mhi + PCIE_RXVECSTATUS, 0);
	/* ath12k_pci_clear_dbg_registers() */
	(void)wrd(Q6_COOKIE);
	sleep_ms(10);
	wwr(WLAON_WARM_SW_ENTRY, 0);
	sleep_ms(10);
	v = wrd(WLAON_SOC_RESET_CAUSE);
	/* ath12k_pci_soc_global_reset() */
	v = rd(mhi + PCIE_SOC_GLOBAL_RESET);
	wr(mhi + PCIE_SOC_GLOBAL_RESET, v | 1);
	rd(mhi + PCIE_SOC_GLOBAL_RESET);
	sleep_ms(10);
	wr(mhi + PCIE_SOC_GLOBAL_RESET, v & ~1u);
	rd(mhi + PCIE_SOC_GLOBAL_RESET);
	sleep_ms(10);
	hakios_say("pcie: the radio reset: global reset %#x, LTSSM %#x, fuse power %#x, warm entry %#x, MHI status %#x, "
	    "execution environment %#x\n", rd(mhi + PCIE_SOC_GLOBAL_RESET), wrd(PCIE_PARF_LTSSM),
	    wrd(WLAON_QFPROM_PWR_CTRL), wrd(WLAON_WARM_SW_ENTRY), rd(mhi + 0x48), rd(mhi + (rd(mhi + 0x28) + 0x28)));
	/* ath12k_mhi_set_mhictrl_reset() */
	wr(mhi + 0x38, 2);
	sleep_ms(10);
}

/*
 * The radio's MSI capability on, its message address a page of ours through the SMMU (Android has it on, at an IOVA
 * of its SMMU too; here it was always off) -- WHAT ITS BOOT ROM NEEDED: it loaded the whole SBL and then failed at a
 * step that did not depend on the image at all (0xef0e0200 in TCSR_PBL_LOGGING, whatever byte was spoiled), and with
 * MSI on it took the SBL and went on to mission mode (2026-10-31, logs/145130-run.log). What it writes lands in
 * msi_page. Called by hakios.mhi.c at every MHI power-up (after any reset of the radio, before its boot ROM is given
 * anything); boot-arg pcie_msi=0: not.
 */
static volatile uint32_t *msi_page;
uint64_t hakios_pcie_dma_map(vm_offset_t va, uint64_t size);

void
hakios_pcie_msi_on(void)
{
	uint32_t cap = rd(endpoint + 0x34) & 0xfc, control, wanted = 1;
	static vm_offset_t va;
	static uint64_t iova;

	PE_parse_boot_argn("pcie_msi", &wanted, sizeof(wanted));
	if (wanted == 0 || endpoint == 0) {
		return;
	}
	for (int n = 0; n < 16 && cap != 0 && (rd(endpoint + cap) & 0xff) != 0x05; n++) {
		cap = (rd(endpoint + cap) >> 8) & 0xfc;
	}
	if (cap == 0 || (rd(endpoint + cap) & 0xff) != 0x05) {
		hakios_say("pcie: the radio's MSI capability NOT FOUND\n");
		return;
	}
	if (va == 0) {
		if (kmem_alloc(kernel_map, &va, PAGE_SIZE, KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) !=
		    KERN_SUCCESS) {
			va = 0;
			return;
		}
		hakios_dcache_to_memory((const void *)va, PAGE_SIZE);
		iova = hakios_pcie_dma_map(va, PAGE_SIZE);
	}
	if (iova == 0) {
		return;
	}
	msi_page = (volatile uint32_t *)va;
	control = rd(endpoint + cap) >> 16;
	wr(endpoint + cap + 4, (uint32_t)iova + 0x40);
	if (control & 0x80) {           /* 64-bit addresses: the data after the high half */
		wr(endpoint + cap + 8, (uint32_t)(iova >> 32));
		wr(endpoint + cap + 0xc, (rd(endpoint + cap + 0xc) & 0xffff0000u) | 0);
	} else {
		wr(endpoint + cap + 8, (rd(endpoint + cap + 8) & 0xffff0000u) | 0);
	}
	/*
	 * enabled, with as many vectors as it can ask for (multiple message capable, bits 3:1 -> multiple message enable,
	 * bits 6:4): 32 here, as Linux's and Android's drivers give it. With one, its firmware came up and then went to
	 * SYSTEM ERROR as its IPC channels started (2026-10-31). Every vector writes the same page.
	 */
	wr(endpoint + cap, (rd(endpoint + cap) & ~(0x71u << 16)) | (1u << 16) | (((control >> 1) & 7) << 20));
	hakios_say("pcie: the radio's MSI at %#x: control %#x -> %#x, address %#llx\n", cap, control,
	    rd(endpoint + cap) >> 16, iova + 0x40);
}

static bool
step_mhi(void)
{
	uint32_t noreset = 0;
	int error;

	if (!radio_smmu()) {
		return false;
	}
	/* boot-arg pcie_noreset=1: the radio as it came up, straight to BHI (as Android does, ~60 ms after WLAN_EN) */
	if (!PE_parse_boot_argn("pcie_noreset", &noreset, sizeof(noreset)) || noreset == 0) {
		radio_reset();
	}
	show_errors("before MHI");
	error = lx_os_mhi_power_up("ath12k/WCN7860/hw2.0/amss.bin", 512u << 10, 512u << 10);
	hakios_say("pcie: MHI's power-up: %d\n", error);
	if (error != 0) {
		/*
		 * the SBL's log (0x1868000, 4 KB, cnss2's for this radio), once an SBL has run: its printable runs, a line each
		 */
		char text[121];
		unsigned n = 0;

		for (uint32_t off = 0; off < 0x1000; off += 4) {
			uint32_t w = wrd(0x1868000 + off);

			for (int b = 0; b < 4; b++) {
				char c = (char)(w >> (8 * b));

				if (c >= 0x20 && c < 0x7f && n < sizeof(text) - 1) {
					text[n++] = c;
				} else if (n > 0 && (c == 0 || c == '\n' || n >= sizeof(text) - 1)) {
					text[n] = 0;
					if (n >= 4) {
						hakios_say("pcie: SBL log: %s\n", text);
					}
					n = 0;
				}
			}
		}
	}
	if (msi_page != NULL) {
		hakios_dcache_to_memory((const void *)msi_page, 0x80);
		hakios_say("pcie: the MSI page after: %08x %08x %08x %08x at +0x40: %08x %08x\n", msi_page[0], msi_page[1],
		    msi_page[2], msi_page[3], msi_page[0x10], msi_page[0x11]);
	}
	show_errors("after MHI");
	show_link("after MHI");
	if (error != 0) {
		/*
		 * Did the SBL get there? Its first two loadable segments (fw/amss20.bin at 0x3000 for 0x17f5000, at 0x19000
		 * for 0x180b000) as the radio's own memory holds them now, through BAR0's window, against the file's bytes
		 */
		static const uint32_t at[2][2] = { { 0x17f5000, 0x3000 }, { 0x180b000, 0x19000 } };
		uint64_t fw_size = 0;
		const uint8_t *fw = hakios_nw_fw_file("fw", "amss20.bin", &fw_size, NULL);

		/*
		 * ... and every loadable segment of the SBL whole (its ELF's program headers): how much of it is the file's, and
		 * where it first is not. With pcie_mrrs=128 the first 4 KB of both segments came through whole, where at 512
		 * only 64 to 128 bytes did (2026-10-31), and the image was still refused: does the rest get there?
		 */
		if (fw != NULL && fw_size > 0x80000 && memcmp(fw, "\177ELF", 4) == 0) {
			uint32_t phoff, phnum, phentsize;

			memcpy(&phoff, fw + 28, 4);
			phentsize = fw[42] | fw[43] << 8;
			phnum = fw[44] | fw[45] << 8;
			for (uint32_t i = 0; i < phnum && phoff + (i + 1) * phentsize <= 0x80000; i++) {
				uint32_t ph[8], same = 0, zero = 0, other = 0, first_bad = ~0u;

				memcpy(ph, fw + phoff + i * phentsize, sizeof(ph));
				if (ph[0] != 1 || ph[4] == 0 || ph[1] + ph[4] > 0x80000) {
					continue;       /* PT_LOAD with bytes in the file only */
				}
				for (uint32_t off = 0; off + 4 <= ph[4]; off += 4) {
					uint32_t radio = wrd(ph[3] + off), file;

					memcpy(&file, fw + ph[1] + off, 4);
					if (radio == file) {
						same++;
					} else {
						if (first_bad == ~0u) {
							first_bad = off;
						}
						if (radio == 0) {
							zero++;
						} else {
							other++;
						}
					}
				}
				hakios_say("pcie: SBL segment %u (file %#x, %#x bytes) at the radio's %#x: %u words the file's, %u zero, %u other; "
				    "first difference at %#x\n", i, ph[1], ph[4], ph[3], same, zero, other, first_bad);
			}
		}
		for (int s = 0; s < 2 && fw != NULL; s++) {
			/* each 64-byte line of the first 4 KB: one letter per word, S the file's, 0 zero where the file is not, x other */
			for (uint32_t line = 0; line < 64; line += 1) {
				char map[17];
				uint32_t same = 0;

				for (uint32_t w = 0; w < 16; w++) {
					uint32_t off = line * 64 + 4 * w, radio = wrd(at[s][0] + off), file;

					memcpy(&file, fw + at[s][1] + off, 4);
					map[w] = radio == file ? 'S' : radio == 0 ? '0' : 'x';
					same += radio == file;
				}
				map[16] = 0;
				if (line < 8 || same != 16) {
					hakios_say("pcie: the radio's memory at %#x: %s\n", at[s][0] + line * 64, map);
				}
			}
		}
	}
	return error == 0;
}

/*
 * Boot-arg peach=1: the Wi-Fi driver (ath12k's object, bsd/dev/hakios.lx.c) started on its own thread, peach_wait
 * seconds after this (default 2), with whatever wifi_* options say what it is to do (scan, join).
 */
/* (12377) board/nw.c's hakios_nw_start (16.5: through hakios.lx.c's hakios_lx_start) */

/*
 * (12377, wifi-2) Bluetooth's half first: board/bt_uart.c pulses BT_EN, patches the chip's PERI core and sends its firmware (a
 * minute at 115200 baud) on a thread of its own; powering the Wi-Fi half in the middle of it is not what 16.5 ever did.
 */
bool hakios_bt_uart_busy(void);
__attribute__((weak)) bool
hakios_bt_uart_busy(void)
{
	return false;
}

static void
peach_thread(__unused void *parameter, __unused wait_result_t result)
{
	uint32_t wait = 2, waited = 0;
	int error;

	PE_parse_boot_argn("peach_wait", &wait, sizeof(wait));
	sleep_ms(wait * 1000);
	while (hakios_bt_uart_busy() && waited < 120) {
		sleep_ms(1000);
		waited++;
	}
	hakios_say("pcie: Bluetooth's half is %s (waited %u s more for it)\n", hakios_bt_uart_busy() ? "STILL BUSY" : "not being brought up",
	    waited);
	hakios_say("pcie: the Wi-Fi driver (ath12k) starts\n");
	{	/* (2026-12-06) nw_pk=1: UniXNU's Peach core in place of the ath12k runtime (board/pk.c) */
		extern bool hakios_pk_wanted(void);
		extern int hakios_pk_start(void);

		error = hakios_pk_wanted() ? hakios_pk_start() : hakios_nw_start();
	}
	hakios_say("pcie: the Wi-Fi driver's start returns %d\n", error);
}

static void
peach_start(void)
{
	thread_t thread;

	if (kernel_thread_start(peach_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}

void
hakios_pcie_init(void)
{
	uint32_t steps = 0;
	static const struct {
		const char *what;
		bool (*step)(void);
	} sequence[] = {
		{ "read the clock controller, the radio's pins and the command database", step_survey },
		{ "the radio's supplies, reference clock and enable pin", step_radio_on },
		{ "PCIe 0's power domains", step_power_domains },
		{ "PCIe 0's clocks, and the controller and PHY reset", step_clocks },
		{ "the PHY", step_phy },
		{ "the link", step_link },
		{ "the radio's configuration space", step_config },
		{ "the radio's registers (BAR0), memory and bus mastering", step_bar },
		{ "the radio's DMA through the SMMU, and its boot loader (SBL) through BHI", step_dma },
		{ "the radio reset, and booted through MHI (bsd/dev/hakios.mhi.c)", step_mhi },
	};

	if (PE_parse_boot_argn("peach", &steps, sizeof(steps)) && steps != 0) {
		uint32_t sync = 0;

		/*
		 * boot-arg peach_sync=1: run here, before the system goes on, for runs on a RAM disk with no system on it (a
		 * thread of its own lost the race to the panic for the missing launchd, 2026-10-31)
		 */
		if (PE_parse_boot_argn("peach_sync", &sync, sizeof(sync)) && sync != 0) {
			uint32_t hold = 0;

			peach_thread(NULL, THREAD_AWAKENED);
			/*
			 * boot-arg peach_hold=1: no further, the kernel kept running (kernel on its own core, bootcpu=1): the loader
			 * then hands over its whole log as it goes, where after the panic for the missing launchd it keeps 32 KB
			 */
			if (PE_parse_boot_argn("peach_hold", &hold, sizeof(hold)) && hold != 0) {
				hakios_say("pcie: peach_hold: the boot stops here\n");
				for (;;) {
					sleep_ms(1000);
				}
			}
			return;
		}
		peach_start();
		return;
	}
	if (!PE_parse_boot_argn("pcie", &steps, sizeof(steps)) || steps == 0) {
		return;
	}
	PE_parse_boot_argn("pcie_pause", &pause_ms, sizeof(pause_ms));
	map_registers();
	PE_parse_boot_argn("pcie_smmu_probe", &smmu_probe, sizeof(smmu_probe));
	PE_parse_boot_argn("pcie_smmu_wait", &smmu_wait_ms, sizeof(smmu_wait_ms));
	for (unsigned i = 0; i < steps && i < sizeof(sequence) / sizeof(sequence[0]); i++) {
		if (i == 8 && steps >= 10) {
			continue;               /* step 9's own boot loader download would leave the boot ROM in error */
		}
		announce(i + 1, sequence[i].what);
		if (!sequence[i].step()) {
			hakios_say("pcie: step %u did not succeed: stopping here\n", i + 1);
			return;
		}
		if (i == 0 || i == 1 || i == 3 || i == 5 || i == 7) {
			char when[24];

			snprintf(when, sizeof(when), "after step %u", i + 1);
			smmu_look(when);
		}
	}
	hakios_say("pcie: done (%u steps)\n", steps);
}
