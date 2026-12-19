/*
 * The vibration motor of the Xiaomi 17 Pro Max (popsicle): a linear resonant actuator driven by a Cirrus Logic
 * CS40L26 -- "cirrus,cs40l26a" in Android's tree; the chip itself says device 0x40A270, revision 0xB2 (the CS40L27
 * of the same family: the same registers, mailbox and ROM effects; our iOS 16.5 port's log, 2026-11-03). Which
 * pins it is on is the board's (haptic { }, feature "haptic-cs40l26"); the chip's registers are this driver's.
 * From Android's device tree (work/dt/popsicle.dts, cs40l26@43) and kernel log:
 *
 *   I2C        the bus of i2c@1980000 (QUP SE13: GPIO 64 data, 65 clock, pulled up), address 0x43, shared with
 *              the speakers' two CS35L43 (0x40, 0x42): done by hand by board/cs35l43.c, one transaction at a time
 *              under its lock (hakios_cs40l26_read / _write there), so the haptics and the amplifiers never meet
 *   reset      GPIO 9, active low (reset-gpios <&tlmm 9 GPIO_ACTIVE_LOW>; pinctrl output-high, 16 mA, no pull)
 *   interrupt  GPIO 80, low when the chip has something to say (level low; only looked at: polled)
 *   supplies   none named in the tree (VA and VP always on, as the amplifiers')
 *   the motor  f0 170 Hz (cirrus,f0-default 0x2a8000, Q10.14); Android's calibration f0 0x2abaca, ReDC 0x44db7:
 *              not used -- the ROM firmware plays its own effects, nothing of Android's firmware is loaded
 *
 * Out of reset the chip's DSP runs its ROM firmware, which plays its own effects when told in its mailbox
 * (Cirrus's cs40l26.h: DSP_VIRTUAL1_MBOX_1 0x13020, which the firmware clears to 0 once it took the command;
 * ROM effects 0x01800000 + n, n 0..38; the buzz generator 0x01800080 + n, n 0..5; stop 0x05000000;
 * PREVENT_HIBER 0x02000003, as Android's log shows it sent). That is what our 16.5 port played (hakios.haptic.c,
 * haptic_phone=2) and what is done here; the Darwin side (/dev/hakios-haptic, the AHSFirmwareReadyNotifier) is
 * board/haptic.c's, for this chip.
 *
 * Nothing here is done unless a boot-arg asks for it (the same `haptic' as board/haptic.c's, which leaves this board
 * to this driver):
 *
 *   haptic=1   a look, reading only: the four pins; if the reset is found released (driven high), the chip's IDs.
 *              Out of the bootloader the chip is expected held in reset: then nothing is put on the bus.
 *   haptic=2   ... and the reset released (low 2 ms, high, 20 ms for its ROM to boot: as our 16.5 driver; it stays
 *              released until the run ends), the IDs, the core's and the power manager's state, the limits and the
 *              latched interrupts read. Nothing is written to the chip.
 *   haptic=3   ... and the latched interrupts cleared, PREVENT_HIBER into its mailbox (taken: the mailbox reads 0
 *              again), the ROM firmware seen running, and Android's limits set (see set_limits()). Nothing moves.
 *   haptic=4   ... and one effect played: haptic_effect=N, 0..38 a ROM effect (default 0, the 16.5 port's tap),
 *              128..133 the buzz generator's 0..5, stopped after 300 ms (a buzz) or let end (an effect; the stop
 *              sent all the same after 300 ms)
 *   haptic=5   everything: 2..3's steps (since 11-26 no effect at boot: no test vibration), each said as "step N of 7", stopping at
 *              the first that fails -- the chip back in reset -- and then the motor for Darwin until the run ends:
 *              what Darwin plays on its "Actuator" device
 *              (components/audio/audio_plugin.c) is written to /dev/hakios-haptic as samples of one channel; each
 *              waveform of Darwin's (a stretch of samples after a pause) a tap -- ROM effect haptic_tap_effect=N
 *              (default 0) -- and one that goes on for longer than a tap that same effect every 60 ms, or the buzz
 *              generator's haptic_buzz=N (renewed every 250 ms), while Darwin plays, stopped when it stops, or after HAPTIC_MAX_MS
 *              at most, after which the motor rests for as long. The ROM's effects have their own strength:
 *              Darwin's loudness is not followed.
 *   haptic=6   5, and the self-test (self_test()): seven groups to be felt and counted, about 22 s, at the start and
 *              once more 75 s later, each group said in the log with what the chip did meanwhile
 *   haptic=7   6 with all of Android's limits in every group: its groups 4 to 7 only (no group without a limit of
 *              Android's, so not the owner's question that 6's first three are), about 12 s, at the start and 75 s later
 *              -- whether the motor is felt at all under what is served (2026-11-25: the boot's effect latched "current
 *              limited" and "VBST brownout", Cirrus's BST_IPK_FLAG and VBBR_FLAG: the limits act on it)
 *
 * (2026-11-25) haptic=5 played -- mailbox taken, no fault -- and nothing was felt. Against the 16.5 port, whose taps
 * were felt, two things differ or were never felt there either: 16.5 set none of Android's limits (the boost's voltage
 * limit is put on while the ROM has set VBST_CTL_1 to 0, the battery's own voltage: read after that run's first
 * effect), and buzz 0 is the chip's one-time-programmed buzz (Cirrus's driver: "BUZZGEN 1 is reserved for OTP buzz";
 * Android never plays it), which may hold nothing. So here only the boost's peak current is lowered (16.5 left the
 * chip's 4.5 A), and a vibration is the tap's effect again and again; haptic=6 says which of it can be felt.
 *
 * Limits, whatever asks: the ROM's effects only (no firmware, no tuning; written are the mailbox, the interrupt flags
 * and the limits, which are only ever lowered to or kept under Android's); no vibration longer than HAPTIC_MAX_MS and
 * a budget over time (HEAT_MAX_US); a watchdog of its own (a thread call, no I2C) that pulls the reset low if a motor
 * that was started is not stopped in time; a fault the chip latches (the boost's over-voltage, under-voltage or short
 * circuit, over-temperature, the amplifier's error, the DC watchdog: IRQ1_EINT_1 bits 20, 21, 22, 26, 27, 28,
 * Cirrus's cs40l26.h), a mailbox nobody acknowledges five times over or a command the firmware does not take, and the
 * chip is put into reset and nothing more is done for the rest of the run. At the run's end (and on a panic's way
 * out) the chip goes back into reset if this driver let it out. (The system does not sleep in this port:
 * kernel/patches/0003-iokit.patch.)
 *
 * Registers: Cirrus's own driver (github.com/CirrusLogic/linux-drivers, branch v5.15-cs40l26: drivers/input/misc/
 * cs40l26.c, include/linux/mfd/cs40l26.h).
 */
#include <kern/clock.h>
#include <kern/thread.h>
#include <kern/thread_call.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <miscfs/devfs/devfs.h>
#include <sys/conf.h>
#include <sys/systm.h>
#include <sys/uio.h>

#include "kernel.h"
#include "board.h"
#include "log.h"

void hakios_haptic_cs40l26_init(void);
void hakios_haptic_cs40l26_quiesce(void);

extern void HakiosHapticsReady(void);             /* iokit/Kernel/BoardHaptics.cpp */
extern void HakiosHapticsGone(void);
extern bool hakios_cs40l26_read(uint32_t reg, uint32_t *value);   /* board/cs35l43.c: the shared bus, under its lock */
extern bool hakios_cs40l26_write(uint32_t reg, uint32_t value);

static vm_offset_t tlmm;
static uint32_t level;
static bool broken, released, leaving;

/* every line to the loader's log as well (and to the console when that may be written) */
HAKIOS_DEFINE_SAY(!leaving && ml_get_interrupts_enabled())

#include "mmio.h"
#include "time.h"

#define wait_ms(ms)             hakios_wait_ms((ms), leaving)   /* (spun on the way out) */

/* ---- pins ------------------------------------------------------------------------------------------ */

#define TLMM_PHYS               (hakios_board()->pins.tlmm)     /* the SoC file's pins { } */
#define HAKIOS_TLMM             tlmm
#include "tlmm.h"

/* the board's haptic { } (popsicle: 64 data, 65 clock, 9 reset, 80 interrupt) */
#define PIN_SDA                 (hakios_board()->haptic.sda)
#define PIN_SCL                 (hakios_board()->haptic.scl)
#define PIN_RESET               (hakios_board()->haptic.reset)
#define PIN_INT                 (hakios_board()->haptic.interrupt)
/* the pins board/cs35l43.c drives its bus on (its SDA and SCL): the board's must be these */
#define CS_BUS_SDA              64
#define CS_BUS_SCL              65

static void
show_pins(void)
{
	const struct {
		unsigned pin;
		const char *what;
	} pins[] = { { PIN_SDA, "I2C data" }, { PIN_SCL, "I2C clock" }, { PIN_RESET, "reset" }, { PIN_INT, "interrupt" } };

	for (unsigned i = 0; i < sizeof(pins) / sizeof(pins[0]); i++) {
		uint32_t cfg = rd(GPIO_CFG(pins[i].pin)), io = rd(GPIO_IO(pins[i].pin));

		say("haptic: gpio%u (%s): function %u, pull %u, %u mA, %s, reads %u\n", pins[i].pin, pins[i].what, (cfg >> 2) & 15,
		    cfg & 3, (((cfg >> 6) & 7) + 1) * 2, (cfg & CFG_OUTPUT) ? (io & 2 ? "drives high" : "drives low") : "input", io & 1);
	}
}

static bool
reset_released(void)
{
	return (rd(GPIO_CFG(PIN_RESET)) & CFG_OUTPUT) && (rd(GPIO_IO(PIN_RESET)) & 2);
}

/* the reset pin as an output of the GPIO function, driving `high' (16 mA, no pull, as Android's pinctrl has it) */
static void
reset_pin(bool high)
{
	gpio_output(PIN_RESET, high, PULL_NONE, 16);
	released = high;
}

/* ---- the chip -------------------------------------------------------------------------------------- */

#define CS_DEVID                0x0
#define CS_REVID                0x4
#define CS_IRQ1_STATUS          0x10004
#define CS_IRQ1_EINT_1          0x10010         /* latched; a 1 written clears a bit */
#define CS_IRQ1_STS_1           0x10090         /* live */
#define CS_MBOX                 0x13020         /* DSP_VIRTUAL1_MBOX_1: a command; the firmware reads it back to 0 */
#define CS_HALO_CORE_CONTROL    0x2BC1000       /* the DSP's core (0x2B80000 + cs_dsp's HALO_CCM_CORE_CONTROL): bit 0 runs */
#define CS_IRQ1_EINT_2          0x10014         /* bits 17..20: the brownout protections' flags */
#define CS_BLOCK_ENABLES2       0x201C
#define CS_VBST_CTL_1           0x3800          /* the boost's highest voltage, 2.5 V + n * 50 mV */
#define CS_VBST_CTL_2           0x3804
#define CS_BST_IPK_CTL          0x3808          /* the boost's peak current, (n + 16) * 50 mA */
#define CS_VPBR_CONFIG          0x6404
#define CS_VBBR_CONFIG          0x6408
/* the ROM firmware's own state, in its memory: where depends on the revision (cs40l26_rom_regs_a1_b0_b1, .._b2) */
static const struct rom {
	uint32_t pm_state;                      /* 0 hibernates, 1 shut down, 2 standby, 3 active */
	uint32_t pm_locks;                      /* + 8: bit 1, kept awake by PREVENT_HIBER */
	uint32_t halo_state;                    /* 2: runs */
} rom_a1 = { 0x2800370, 0x2800378, 0x2800FA8 }, rom_b2 = { 0x2801F98, 0x2801FA0, 0x2806AF8 };
static const struct rom *rom = &rom_a1;         /* (chip_answers() says which) */
#define PM_STANDBY              2
#define PM_ACTIVE               3
#define PM_LOCK3_OFFSET         8
#define PM_LOCK3                (1u << 1)
#define HALO_RUNS               2

#define CS_ROM_EFFECT(n)        (0x01800000u + (n))     /* n 0..38 */
#define CS_ROM_EFFECTS          39
#define CS_BUZZ(n)              (0x01800080u + (n))     /* n 0..5 */
#define CS_BUZZES               6
#define CS_STOP                 0x05000000u
#define CS_PREVENT_HIBER        0x02000003u

/* IRQ1_EINT_1: the boost's over-voltage (20), under-voltage (21) and short circuit (22), over-temperature (26), the
 * amplifier's error (27), the DC watchdog (28); the boost at its current limit (23), power-up done (17), power-down
 * done (16), the mailbox written (31) are not faults */
#define CS_FAULTS               (1u << 20 | 1u << 21 | 1u << 22 | 1u << 26 | 1u << 27 | 1u << 28)

#define HAPTIC_MAX_MS           1000
#define GUARD_MS                (HAPTIC_MAX_MS + 250)   /* the watchdog's: longer than any stop of ours takes */
#define TAKEN_MS                100             /* how long the firmware has to take a command (Cirrus's: 100 times 1 ms) */
#define MBOX_TRIES              5               /* a chip that hibernates leaves the first transaction unanswered (Android's
                                                 * log: "Failed to write to 0x13020, attempt(s) = 1") */

static unsigned step;                           /* haptic=5's, for the log */
static const char *step_name = "";

static void
next_step(const char *what)
{
	step_name = what;
	say("haptic: step %u of 7: %s\n", ++step, what);
}

static void
give_up(const char *why)
{
	broken = true;
	if (step != 0 && step < 7) {
		say("haptic: STOPPED AT STEP %u of 7 (%s)\n", step, step_name);
	}
	say("haptic: %s: THE CHIP IS PUT INTO RESET (gpio%u low) and nothing more is done\n", why, PIN_RESET);
	if (tlmm != 0) {
		reset_pin(false);
	}
}

static bool
get(uint32_t reg, uint32_t *value)
{
	if (!hakios_cs40l26_read(reg, value)) {
		say("haptic: %#x NOT READ: nobody acknowledged at 0x43\n", reg);
		return false;
	}
	return true;
}

/* A command into the mailbox, tried again while the chip does not answer; true once written -- and, if `taken' is
 * asked, once the firmware has taken it (the mailbox back at 0), or the chip is given up on. */
static bool
mbox(uint32_t command, bool taken, bool tell)
{
	uint32_t back = 0xffffffff;
	unsigned attempt, waited;

	for (attempt = 1; attempt <= MBOX_TRIES; attempt++) {
		if (broken) {
			return false;
		}
		if (hakios_cs40l26_write(CS_MBOX, command)) {
			break;
		}
		wait_ms(1);
	}
	if (attempt > MBOX_TRIES) {
		give_up("the mailbox was not acknowledged");
		return false;
	}
	if (!taken) {
		return true;
	}
	for (waited = 0; waited < TAKEN_MS; waited++) {
		if (hakios_cs40l26_read(CS_MBOX, &back) && back == 0) {
			break;
		}
		if (broken) {
			return false;
		}
		wait_ms(1);
	}
	if (tell || back != 0) {
		say("haptic: mailbox <- 0x%08x (attempt %u): %s\n", command, attempt,
		    back == 0 ? "taken" : "NOT TAKEN (the mailbox still reads it)");
	}
	if (back != 0) {
		give_up("the firmware did not take the command");
		return false;
	}
	return true;
}

/*
 * The watchdog: from the time the motor is started until it is known to be stopped. It does not need the bus (nor this
 * driver's thread, which may wait for it behind the amplifiers): the reset pin low, and the chip is silent.
 */
static thread_call_t guard_call;
static volatile uint64_t guarded_us;            /* when the motor was started; 0: it is not going */

static void
guard_fired(__unused thread_call_param_t p0, __unused thread_call_param_t p1)
{
	uint64_t began = guarded_us;

	if (began != 0 && !leaving && !broken && now_us() - began >= GUARD_MS * 1000ull) {
		give_up("THE WATCHDOG: the motor was not stopped in time");
	}
}

static void
guard_start(void)
{
	uint64_t deadline;

	guarded_us = now_us();
	clock_interval_to_deadline(GUARD_MS + 1, NSEC_PER_MSEC, &deadline);
	thread_call_enter_delayed(guard_call, deadline);
}

static bool
motor_stop(bool tell)
{
	if (!mbox(CS_STOP, true, tell)) {
		return false;                   /* (given up on: in reset) */
	}
	guarded_us = 0;
	thread_call_cancel(guard_call);
	return true;
}

/* The latched interrupts: false, and the chip given up on, if one is a fault. */
static bool
healthy(const char *when)
{
	uint32_t flags = 0;

	if (broken) {
		return false;
	}
	if (!get(CS_IRQ1_EINT_1, &flags)) {
		give_up("the flags could not be read");
		return false;
	}
	if (flags & CS_FAULTS) {
		say("haptic: %s: the chip latched 0x%08x:%s%s%s%s%s%s\n", when, flags, flags & 1u << 20 ? " BOOST OVER-VOLTAGE" : "",
		    flags & 1u << 21 ? " BOOST UNDER-VOLTAGE" : "", flags & 1u << 22 ? " BOOST SHORT CIRCUIT" : "",
		    flags & 1u << 26 ? " OVER-TEMPERATURE" : "", flags & 1u << 27 ? " AMPLIFIER ERROR" : "",
		    flags & 1u << 28 ? " DC AT THE MOTOR" : "");
		give_up("a fault");
		return false;
	}
	return true;
}

/* who the chip is: true for one Cirrus's driver knows (its cs40l26_part_num_resolve()) */
static bool
chip_answers(void)
{
	uint32_t id = 0, rev = 0;
	bool l26, l27;

	if (!hakios_cs40l26_read(CS_DEVID, &id) || !hakios_cs40l26_read(CS_REVID, &rev)) {
		say("haptic: nobody answers at 0x43 on the bus of gpio%u/%u\n", PIN_SDA, PIN_SCL);
		return false;
	}
	id &= 0xffffff;
	rev &= 0xff;
	l26 = id == 0x40a260 && (rev == 0xa1 || rev == 0xb0);
	l27 = id == 0x40a270 && (rev == 0xa1 || rev == 0xb0 || rev == 0xb1 || rev == 0xb2);
	rom = rev == 0xb2 ? &rom_b2 : &rom_a1;
	say("haptic: the chip at 0x43 is device %#x revision %#x%s\n", id, rev, l26 ? ", a CS40L26" :
	    l27 ? ", a CS40L27 (the CS40L26's family)" : ": NOT A CS40L26/27 OF A KNOWN REVISION, left alone");
	return l26 || l27;
}

/* What the chip's core and its ROM firmware say they are doing (read only). */
static void
show_state(const char *when)
{
	const struct {
		uint32_t reg;
		const char *name;
	} regs[] = {
		{ CS_HALO_CORE_CONTROL, "core control" }, { rom->halo_state, "ROM halo state" },
		{ rom->pm_state, "power state" }, { rom->pm_locks + PM_LOCK3_OFFSET, "power lock 3" },
		{ CS_IRQ1_STATUS, "IRQ1 status" }, { CS_IRQ1_EINT_1, "latched" }, { CS_IRQ1_EINT_2, "latched 2" },
		{ CS_IRQ1_STS_1, "live" }, { CS_MBOX, "mailbox" }, { CS_BST_IPK_CTL, "boost peak" }, { CS_VBST_CTL_1, "boost volts" },
		{ CS_VBST_CTL_2, "boost volts 2" }, { CS_VPBR_CONFIG, "vpbr" }, { CS_VBBR_CONFIG, "vbbr" },
		{ CS_BLOCK_ENABLES2, "enables 2" },
	};
	char line[300];
	int at = 0;

	for (unsigned i = 0; i < sizeof(regs) / sizeof(regs[0]) && at < (int)sizeof(line) - 40; i++) {
		uint32_t value = 0;

		if (regs[i].reg == CS_BST_IPK_CTL) {    /* (the limits on a line of their own: a line of the log has 400) */
			say("haptic: %s:%s\n", when, line);
			at = 0;
		}
		if (hakios_cs40l26_read(regs[i].reg, &value)) {
			at += snprintf(line + at, sizeof(line) - (size_t)at, " %s %#x;", regs[i].name, value);
		} else {
			at += snprintf(line + at, sizeof(line) - (size_t)at, " %s NOT READ;", regs[i].name);
		}
	}
	say("haptic: %s:%s gpio%u (interrupt) reads %u\n", when, line, PIN_INT, gpio_get(PIN_INT));
}

/* the latched interrupts as found (said), then cleared: what is latched after this is the run's */
static bool
clear_latched(void)
{
	uint32_t flags = 0;

	if (!get(CS_IRQ1_EINT_1, &flags)) {
		give_up("the flags could not be read");
		return false;
	}
	if (flags != 0) {
		say("haptic: latched before this run: 0x%08x%s; cleared\n", flags, flags & CS_FAULTS ? " (a fault among them: it was "
		    "latched before this driver played anything)" : "");
		if (!hakios_cs40l26_write(CS_IRQ1_EINT_1, flags)) {
			give_up("the flags could not be cleared");
			return false;
		}
	}
	return true;
}

/* PREVENT_HIBER, and the ROM firmware seen awake and running (Cirrus's cs40l26_pm_state_transition() and the check of
 * its cs40l26_dsp_pre_config()) */
static bool
firmware_runs(void)
{
	uint32_t state = 0, lock = 0, halo = 0;

	for (unsigned attempt = 0; attempt < 5; attempt++) {
		if (!mbox(CS_PREVENT_HIBER, true, attempt == 0)) {
			return false;
		}
		if (get(rom->pm_state, &state) && get(rom->pm_locks + PM_LOCK3_OFFSET, &lock) && get(rom->halo_state, &halo) &&
		    ((state & 0xff) == PM_ACTIVE || ((state & 0xff) == PM_STANDBY && (lock & PM_LOCK3))) && halo == HALO_RUNS) {
			say("haptic: the ROM firmware runs and is kept awake (power state %u, lock 3 %#x, halo state %u)\n",
			    state & 0xff, lock, halo);
			return true;
		}
		wait_ms(5);
	}
	say("haptic: the ROM firmware: power state %u (wanted: 3, or 2 with lock 3's bit 1), lock 3 %#x, halo state %#x (wanted: 2)\n",
	    state & 0xff, lock, halo);
	give_up("the ROM firmware does not run");
	return false;
}

/* one of the chip's protections: the field `mask' of `reg' to `value', and it must read back so */
static bool
protect(const char *what, uint32_t reg, uint32_t mask, uint32_t value)
{
	uint32_t old = 0, now = 0;

	if (!get(reg, &old)) {
		give_up("a limit could not be read");
		return false;
	}
	if ((old & mask) != value && !hakios_cs40l26_write(reg, (old & ~mask) | value)) {
		give_up("a limit was not acknowledged");
		return false;
	}
	if (!get(reg, &now) || (now & mask) != value) {
		say("haptic: %s: %#x is %#x, was %#x, wanted %#x of %#x\n", what, reg, now, old, value, mask);
		give_up("a limit does not stick");
		return false;
	}
	say("haptic: %s: %#x -> %#x\n", what, old, now);
	return true;
}

/* one that Android sets to `most': lowered to that if it is above, else left alone (never raised) */
static bool
no_more_than(const char *what, uint32_t reg, uint32_t mask, uint32_t most)
{
	uint32_t old = 0;

	if (!get(reg, &old)) {
		give_up("a limit could not be read");
		return false;
	}
	return protect(what, reg, mask, (old & mask) < most ? old & mask : most);
}

/*
 * Android's limits for this phone (the tree's cs40l26@43, by the same arithmetic as Cirrus's cs40l26_bst_ipk_config(),
 * cs40l26_bst_ctl_config() and cs40l26_brwnout_prevention_init()). Out of reset the chip's own are looser: 4.5 A
 * (0x4A), and no brownout protection unless its ROM sets it. (Not needed again: the chip is kept out of hibernation.)
 *
 *   boost peak current   cirrus,bst-ipk-microamp 4000000: / 50000 - 16
 *   boost voltage        not in the tree: Cirrus's 11 V, (11000000 - 2500000) / 50000, and the limit enabled
 *   VP brownout          thld 2781500 uV / 47000 - 51 = 8; at most 9 dB; attack step 1, rate 1; wait 1; release 2
 *   VBST brownout        thld 656260 uV / 55000 + 1 = 12; at most 4 dB; the same otherwise
 */
#define BST_IPK                 (4000000u / 50000 - 16)
#define BST_CTL                 ((11000000u - 2500000) / 50000)
#define BST_CTL_LIM_EN          (1u << 2)
#define VXBR(thld, db)          ((thld) | (db) << 8 | 1u << 12 | 1u << 16 | 1u << 19 | 2u << 21)
#define VXBR_FIELDS             0xffff1fu       /* (the top byte stays the chip's) */
#define VBBR_FIELDS             0xffff3fu
#define VPBR_VBBR_EN            (1u << 12 | 1u << 13)

/* how many of them: 0 none (as our 16.5 port), 1 the peak current (what is served with), 2 and the brownouts,
 * 3 and the boost's voltage limit (Android's all) */
#define LIMITS_SERVED           3u /* (main session 11-25: all of Android's limits, as batch 8; 1u = peak current alone, the agent's) */

static bool
set_limits(unsigned much)
{
	return (much < 1 || no_more_than("boost peak current (0x40: 4.0 A)", CS_BST_IPK_CTL, 0xff, BST_IPK)) &&
	       (much < 2 ||
	       (protect("battery brownout", CS_VPBR_CONFIG, VXBR_FIELDS, VXBR(2781500u / 47000 - 51, 9u)) &&
	       protect("boost brownout", CS_VBBR_CONFIG, VBBR_FIELDS, VXBR(656260u / 55000 + 1, 4u)) &&
	       protect("brownout protections on", CS_BLOCK_ENABLES2, VPBR_VBBR_EN, VPBR_VBBR_EN))) &&
	       (much < 3 ||
	       (no_more_than("boost voltage (0xaa: 11 V)", CS_VBST_CTL_1, 0xff, BST_CTL) &&
	       protect("boost voltage limit on", CS_VBST_CTL_2, BST_CTL_LIM_EN, BST_CTL_LIM_EN)));
}

/* ---- haptic=6: the self-test -------------------------------------------------------------------------- */

static uint32_t tap_effect, buzz;               /* haptic_tap_effect=, haptic_buzz= */
static bool buzz_asked;                         /* haptic_buzz= given: a vibration is that buzz */

#define CS_GLOBAL_ENABLES       0x2014
#define CS_VBBR_STATUS          0x6410          /* bits 7..0: the boost's voltage, 62.5 mV a step (Cirrus's
                                                 * VXBR_STATUS_DIV_STEP 625; seen only while the protection is on) */
#define VIBRATE_RENEW_US        60000           /* a vibration: the tap's effect again this often */

/* What the chip does while something plays: for about `ms', then said in one line (the latched flags: since the last reset).
 * The bits 15..17 of the first are the amplifier's enable, power-down done, power-up done (as CS35L43's). */
static bool
watch(const char *what, uint32_t ms, uint32_t command, uint32_t again_us)
{
	uint64_t began = now_us(), last = began;
	uint32_t state = 0, on = 0, boost = 0, v = 0, most = 0, seen = 0, vbst = 0, vbst2 = 0, e1 = 0, e2 = 0;
	unsigned looks = 0, active = 0, enabled = 0;

	while (!broken && now_us() - began < ms * 1000ull) {
		if (again_us != 0 && now_us() - last >= again_us && now_us() - began + again_us <= ms * 1000ull) {
			last = now_us();
			if (!mbox(command, false, false)) {
				return false;
			}
		}
		if (!get(rom->pm_state, &state) || !get(CS_GLOBAL_ENABLES, &on) || !get(CS_VBBR_STATUS, &v) ||
		    !get(CS_VBST_CTL_1, &boost)) {
			return false;
		}
		looks++;
		active += (state & 0xff) == PM_ACTIVE;
		enabled += on & 1;
		most = (v & 0xff) > most ? v & 0xff : most;
		seen = (boost & 0xff) > seen ? boost & 0xff : seen;
		vbst = boost;
	}
	(void)hakios_cs40l26_read(CS_VBST_CTL_2, &vbst2);
	(void)hakios_cs40l26_read(CS_IRQ1_EINT_1, &e1);
	(void)hakios_cs40l26_read(CS_IRQ1_EINT_2, &e2);
	say("haptic: test: %s: %u looks: firmware active %u, output enabled %u; boost asked for at most %#x, now %#x/%#x; "
	    "boost seen at most %u mV; latched %#x %#x%s\n", what, looks, active, enabled, seen, vbst, vbst2,
	    most * 125 / 2, e1, e2, (e1 & 1u << 17) ? " (the amplifier has powered up)" : "");
	return !broken;
}

/* the chip out of a fresh reset, awake, with that many of the limits */
static bool
fresh(unsigned limits)
{
	reset_pin(false);
	wait_ms(2);
	reset_pin(true);
	wait_ms(20);
	return chip_answers() && clear_latched() && firmware_runs() && set_limits(limits);
}

/* `ticks' of the tap's effect, 300 ms apart */
static bool
ticks(unsigned count)
{
	for (unsigned i = 0; i < count; i++) {
		guard_start();
		if (!mbox(CS_ROM_EFFECT(tap_effect), true, false) || !watch(i == 0 ? "tick 1" : "tick", 150, 0, 0) ||
		    !motor_stop(false) || !healthy("in the test")) {
			return false;
		}
		wait_ms(150);
	}
	return true;
}

/* one long one, 600 ms: the buzz `command', or the tap's effect every 60 ms */
static bool
long_one(const char *what, uint32_t command, uint32_t again_us)
{
	guard_start();
	return mbox(command, true, true) && watch(what, 600, command, again_us) && motor_stop(false) &&
	       healthy("in the test");
}

/*
 * The groups, 1.5 s apart; what is felt says which limits the motor can do with, and whether the buzz is one.
 * The ticks before any limit are our 16.5 port's, felt on this phone (2026-11-01).
 */
static bool
self_test(const char *when)
{
	static const char *const with[] = { "nothing limited, as 16.5", "the peak current limited", "and the brownouts",
		                            "and the boost's voltage (all of Android's)" };
	bool ok = true;

	say("haptic: SELF-TEST (%s): hold the phone%s\n", when, level == 7 ? " (haptic=7: groups 4 to 7, all of Android's limits)" : "");
	for (unsigned limits = level == 7 ? 3 : 0; limits < 4 && ok; limits++) {
		say("haptic: test: GROUP %u: %u short ticks (%s)\n", limits + 1, limits + 2, with[limits]);
		ok = fresh(limits) && ticks(limits + 2);
		wait_ms(1500);
	}
	if (ok && (ok = fresh(LIMITS_SERVED))) {
		say("haptic: test: GROUP 5: ONE LONG one, 600 ms (buzz %u)\n", buzz);
		ok = long_one("buzz", CS_BUZZ(buzz), 0);
		wait_ms(1500);
	}
	if (ok) {
		say("haptic: test: GROUP 6: ONE LONG one, 600 ms (ROM effect %u every 60 ms)\n", tap_effect);
		ok = long_one("effects", CS_ROM_EFFECT(tap_effect), VIBRATE_RENEW_US);
		wait_ms(1500);
	}
	if (ok) {
		say("haptic: test: GROUP 7: TWO long ones, 600 ms each (ROM effect %u every 60 ms)\n", tap_effect);
		ok = long_one("effects", CS_ROM_EFFECT(tap_effect), VIBRATE_RENEW_US);
		wait_ms(400);
		ok = ok && long_one("effects", CS_ROM_EFFECT(tap_effect), VIBRATE_RENEW_US);
	}
	if (!ok && !broken) {
		give_up("the self-test stopped");
	}
	say("haptic: SELF-TEST %s\n", ok ? "done: which groups were felt?" : "STOPPED");
	return ok;
}

/* ---- haptic=5: the motor for Darwin ------------------------------------------------------------------- */

#define ACTIVE_US               30000           /* a write that was not silence counts for this long */
#define SILENT_BELOW            256             /* of 32768: samples no larger are silence */
#define TAP_US                  60000           /* longer than this, and it is a vibration, not a tap */
#define SETTLE_US               4000            /* how long Darwin's waveform is heard before the tap starts */
#define BUZZ_RENEW_US           250000          /* the buzz told again while Darwin goes on (as the 16.5 port) */
#define HEAT_MAX_US             6000000         /* vibration in all, paid back at half of the time that passes */
#define TEST_AGAIN_US           75000000        /* haptic=6: the self-test's second time, after the first */
#define TOLD_EVENTS             100             /* the first so many taps and vibrations are each said */

static volatile uint64_t heard_us;              /* when the last write that was not silence came */
static volatile uint64_t quiet_us;              /* when the last write that was silence came */
static volatile uint64_t onset_us;              /* when Darwin's last waveform began */
static volatile uint32_t heard_peak;            /* the largest sample of that waveform */
static uint64_t written_frames;
static unsigned taps, loops, capped;

/* From the audio server's I/O thread: never waits. */
static int
haptic_write(__unused dev_t dev, struct uio *uio, __unused int ioflag)
{
	int16_t samples[256];
	int error = 0;

	while (uio_resid(uio) >= 2) {
		user_ssize_t bytes = uio_resid(uio);
		uint32_t peak = 0;

		if (bytes > (user_ssize_t)sizeof(samples)) {
			bytes = sizeof(samples);
		}
		bytes &= ~(user_ssize_t)1;
		if ((error = uiomove((caddr_t)samples, (int)bytes, uio)) != 0) {
			break;
		}
		for (unsigned i = 0; i < bytes / 2; i++) {
			uint32_t v = samples[i] < 0 ? (uint32_t)-(int32_t)samples[i] : (uint32_t)samples[i];

			peak = v > peak ? v : peak;
		}
		written_frames += (uint64_t)bytes / 2;
		if (peak > SILENT_BELOW) {
			uint64_t now = now_us();

			if (heard_us == 0 || quiet_us > heard_us || now - heard_us >= ACTIVE_US) {
				onset_us = now;
				heard_peak = 0;
			}
			heard_us = now;
			if (peak > heard_peak) {
				heard_peak = peak;
			}
		} else {
			quiet_us = now_us();
		}
	}
	return error;
}

static int
haptic_open(__unused dev_t dev, __unused int flags, __unused int type, __unused struct proc *p)
{
	return 0;
}

static const struct cdevsw haptic_cdevsw = {
	.d_open = haptic_open, .d_close = haptic_open, .d_read = eno_rdwrt, .d_write = haptic_write,
	.d_ioctl = eno_ioctl, .d_stop = eno_stop, .d_reset = eno_reset, .d_select = eno_select,
	.d_mmap = eno_mmap, .d_strategy = eno_strat, .d_type = 0
};

static void
serve(void)
{
	enum { IDLE, TAP, LOOP, REST } state = IDLE;
	uint64_t served = now_us();
	unsigned tests = 0;
	uint64_t since = 0, rest_until = 0, last_look = 0, tap_onset = 0, renewed = 0, heat = 0, last = now_us();
	int major = cdevsw_add(-1, &haptic_cdevsw);

	if (major < 0 || devfs_make_node(makedev(major, 0), DEVFS_CHAR, UID_ROOT, GID_WHEEL, 0666, "hakios-haptic") == NULL) {
		say("haptic: /dev/hakios-haptic cannot be made\n");
		return;
	}
	say("haptic: THE MOTOR PLAYS WHAT DARWIN PLAYS ON ITS ACTUATOR (/dev/hakios-haptic) from here on, until the run ends: "
	    "taps as ROM effect %u, vibrations as %s %u\n", tap_effect, buzz_asked ? "buzz" : "every 60 ms ROM effect",
	    buzz_asked ? buzz : tap_effect);
	HakiosHapticsReady();           /* the service Darwin's haptic server waits for (iokit/Kernel/BoardHaptics.cpp) */
	while (!broken) {
		uint64_t now = now_us();
		bool active = heard_us != 0 && now - heard_us < ACTIVE_US;
		uint32_t peak = heard_peak;
		uint64_t passed = now - last;

		/* (the file and Darwin's service are there already: what Darwin plays meanwhile is not played) */
		if (level >= 6 && state == IDLE && tests < 2 && (tests == 0 || now - served >= TEST_AGAIN_US)) {
			(void)self_test(tests++ == 0 ? "at the start" : "again");
			served = now_us();
			tap_onset = onset_us;
			last = now_us();
			continue;
		}
		last = now;
		heat = state == LOOP ? heat + passed : heat > passed / 2 ? heat - passed / 2 : 0;
		switch (state) {
		case IDLE:
		case TAP:
			/* a waveform of Darwin's that has begun (after a pause: each tap of a series is one) is a tap */
			if (active && onset_us != tap_onset && now - onset_us >= SETTLE_US) {
				tap_onset = onset_us;
				if (!mbox(CS_ROM_EFFECT(tap_effect), false, false)) {
					break;
				}
				state = TAP;
				since = now;
				taps++;
				if (taps + loops <= TOLD_EVENTS) {
					say("haptic: tap %u: Darwin's waveform peaks at %u of 32768: ROM effect %u\n", taps, peak, tap_effect);
				}
				break;
			}
			if (state == IDLE) {
				break;
			}
			/* one that goes on without a pause: a vibration */
			if (active && quiet_us < tap_onset && now - since > TAP_US) {
				guard_start();
				if (buzz_asked ? mbox(CS_STOP, true, false) && mbox(CS_BUZZ(buzz), false, false) :
				    mbox(CS_ROM_EFFECT(tap_effect), false, false)) {
					state = LOOP;
					renewed = now;          /* (since: the tap's start, it counts) */
					loops++;
					if (taps + loops <= TOLD_EVENTS) {
						say("haptic: vibration %u: Darwin goes on playing (peak %u): %s %u, %u ms at most\n", loops, peak,
						    buzz_asked ? "buzz" : "every 60 ms ROM effect", buzz_asked ? buzz : tap_effect,
						    HAPTIC_MAX_MS);
					}
				}
			} else if (!active && now - since > TAP_US) {
				state = IDLE;   /* (a ROM effect ends by itself) */
			}
			break;
		case LOOP:
			if (!active || now - since > HAPTIC_MAX_MS * 1000ull || heat > HEAT_MAX_US) {
				bool cut = active;

				if (cut) {
					capped++;
					rest_until = now + (heat > HEAT_MAX_US ? 2 : 1) * HAPTIC_MAX_MS * 1000ull;
				}
				if (motor_stop(false)) {
					state = cut ? REST : IDLE;
					if (taps + loops <= TOLD_EVENTS + 1) {
						say("haptic: vibration %u: %s after %llu ms\n", loops, cut ? "CUT at the limit" :
						    "Darwin stopped, and so does the motor", (now - since) / 1000);
					}
				}
			} else if (now - renewed >= (buzz_asked ? BUZZ_RENEW_US : VIBRATE_RENEW_US)) {
				renewed = now;
				(void)mbox(buzz_asked ? CS_BUZZ(buzz) : CS_ROM_EFFECT(tap_effect), false, false);
			}
			break;
		case REST:
			if (now >= rest_until) {
				state = IDLE;
			}
			break;
		}
		if (!broken && state != IDLE && state != REST && now - last_look > 50000) {
			last_look = now;
			if (!healthy("while playing")) {
				break;
			}
		}
		wait_ms(4);
	}
	say("haptic: the motor is given up on (%u taps and %u vibrations played, %u cut at %u ms)\n", taps, loops, capped,
	    HAPTIC_MAX_MS);
	if (!leaving) {
		HakiosHapticsGone();
	}
}

/* haptic=4 and, as its test, 5: one effect (haptic_effect=N: 0..38 a ROM effect, 128..133 a buzz) */
static bool
play_one(void)
{
	uint32_t effect = 0, command, held = 0;
	bool is_buzz;

	PE_parse_boot_argn("haptic_effect", &effect, sizeof(effect));
	is_buzz = effect >= 128 && effect < 128 + CS_BUZZES;
	if (!is_buzz && effect >= CS_ROM_EFFECTS) {
		effect = 0;
	}
	command = is_buzz ? CS_BUZZ(effect - 128) : CS_ROM_EFFECT(effect);
	say("haptic: %s %u is played once\n", is_buzz ? "buzz" : "ROM effect", is_buzz ? effect - 128 : effect);
	if (!healthy("before playing")) {
		return false;
	}
	guard_start();
	if (!mbox(command, true, true)) {
		return false;
	}
	wait_ms(300);
	if (!motor_stop(true) || !healthy("after playing")) {
		return false;
	}
	show_state("after playing");
	if (!get(CS_BST_IPK_CTL, &held) || (held & 0xff) > BST_IPK) {
		give_up("the boost's current limit did not stay");
		return false;
	}
	say("haptic: played; no fault latched, the limits stayed\n");
	return true;
}

static void
haptic_thread(__unused void *parameter, __unused wait_result_t result)
{
	tlmm = ml_io_map(TLMM_PHYS, TLMM_SIZE);
	say("haptic: level %u on the CS40L26 at 0x43: %s\n", level, level == 1 ? "a look, reading only" :
	    level == 2 ? "the reset released, the chip read" : level == 3 ? "kept awake, its limits set, nothing played" :
	    level == 4 ? "one effect played" : level == 5 ? "the motor for Darwin" : level == 6 ?
	    "the self-test, then the motor for Darwin" : "the self-test under all of Android's limits, then the motor for Darwin");
	guard_call = thread_call_allocate(guard_fired, NULL);
	next_step("the pins as found");
	show_pins();
	if (level == 1) {
		if (!reset_released()) {
			say("haptic: the reset (gpio%u) does not drive high: the chip is held in reset, the bus not touched "
			    "(haptic=2 releases it)\n", PIN_RESET);
		} else if (chip_answers()) {
			show_state("as found");
		}
		say("haptic: done\n");
		thread_terminate(current_thread());
	}
	next_step("out of reset, who it is");
	if (!reset_released()) {
		say("haptic: the reset is released: gpio%u low for 2 ms, then high; 20 ms for the ROM to start\n", PIN_RESET);
		reset_pin(false);
		wait_ms(2);
		reset_pin(true);
		wait_ms(20);
	} else {
		/* (a run before this one that did not get to put it back: this run's all the same, and put back at its end) */
		say("haptic: the reset is found released already (gpio%u drives high)\n", PIN_RESET);
		released = true;
	}
	if (!chip_answers()) {
		give_up("the chip does not answer");
	} else {
		show_state("out of reset");
		if (level >= 3) {
			bool ok;

			next_step("the latched interrupts cleared");
			ok = clear_latched();
			if (ok) {
				next_step("the ROM firmware awake");
				ok = firmware_runs();
			}
			if (ok) {
				next_step("the peak current limited");
				ok = set_limits(LIMITS_SERVED);
			}
			/* (2026-11-26) only haptic=4 plays its effect at boot: the owner wants no test vibration in a normal boot
			   (haptic=5: the motor for Darwin only) */
			if (ok && level == 4) {
				next_step("one effect played");
				ok = play_one();
			}
			if (ok && level >= 5) {
				next_step("the motor for Darwin");
				serve();
			}
		}
	}
	step = 0;
	say("haptic: done\n");
	thread_terminate(current_thread());
}

void
hakios_haptic_cs40l26_init(void)
{
	thread_t thread;

	if (!PE_parse_boot_argn("haptic", &level, sizeof(level)) || level == 0) {
		return;
	}
	if (!hakios_board_has(HAKIOS_HAS_HAPTIC_CS40L26)) {
		level = 0;      /* (quietly: board/haptic.c says what a board without either has) */
		return;
	}
	if (hakios_board()->pins.tlmm == 0) {
		say("haptic: disabled: the SoC file does not say where the pins are (pins { })\n");
		level = 0;
		return;
	}
	if (PIN_SDA != CS_BUS_SDA || PIN_SCL != CS_BUS_SCL) {
		say("haptic: disabled: the board's haptic { } has the bus on gpio%u/%u, board/cs35l43.c drives it on %u/%u\n",
		    PIN_SDA, PIN_SCL, CS_BUS_SDA, CS_BUS_SCL);
		level = 0;
		return;
	}
	if (level > 7) {
		level = 7;
	}
	if (PE_parse_boot_argn("haptic_tap_effect", &tap_effect, sizeof(tap_effect)) && tap_effect >= CS_ROM_EFFECTS) {
		say("haptic: haptic_tap_effect=%u: the ROM has effects 0..%u; 0 taken\n", tap_effect, CS_ROM_EFFECTS - 1);
		tap_effect = 0;
	}
	buzz_asked = PE_parse_boot_argn("haptic_buzz", &buzz, sizeof(buzz));
	if (buzz_asked && buzz >= CS_BUZZES) {
		say("haptic: haptic_buzz=%u: the buzz generator has 0..%u; 0 taken\n", buzz, CS_BUZZES - 1);
		buzz = 0;
	}
	if (kernel_thread_start(haptic_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}

/* At the run's end and on a panic's way out: the chip back into reset, if it was let out (no I2C here). */
void
hakios_haptic_cs40l26_quiesce(void)
{
	if (released && tlmm != 0) {
		leaving = true;
		reset_pin(false);
		if (level >= 5) {
			say("haptic: at the run's end: %u taps and %u vibrations played (%u cut at %u ms), from %llu frames Darwin "
			    "wrote; the chip is held in reset\n", taps, loops, capped, HAPTIC_MAX_MS, written_frames);
		}
	}
}
