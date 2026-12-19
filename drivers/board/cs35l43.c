/*
 * The speakers of the Xiaomi 17 Pro Max (popsicle): their two amplifiers, Cirrus Logic CS35L43s. Every address below
 * belongs to this phone, and nothing here is touched unless hakios.adsp.c's adsp_play=2 asks for it.
 *
 * From Android's live device tree (backup/device-tree.dtb): both on the bus of i2c@1980000 (QUP SE13: GPIO 64 data,
 * 65 clock, pulled up), "B" at 0x40 (reset GPIO 10, interrupt 11) and "T" at 0x42 (reset GPIO 54, interrupt 47, and
 * GPIO 174 switching its output between the top speaker and the earpiece: low, "rcv_gpio_low", is the speaker). The
 * haptics' CS40L26 at 0x43 shares the bus and is never addressed here. The tree names no supplies: VA and VP are on.
 * They are fed by the primary TDM interface, which the audio DSP drives: four slots of 32 bits at 48 kHz, a bit clock
 * of 6.144 MHz; T takes slot 0, B slot 1 (Android's mixer paths: "ASPRX1 Slot Position").
 *
 * What is done, per amplifier, is what Xiaomi's driver does (MiCode vendor_qcom_opensource_audio-kernel, branch
 * annibale-w-oss, asoc/codecs/cs35l43: cs35l43_probe, cs35l43_set_pdata, cs35l43_pcm_startup / set_dai_fmt /
 * hw_params / component_set_sysclk / pll_config, cs35l43_main_amp_event), with one difference: Android has the
 * amplifier's own DSP run Cirrus's "Protection" firmware and the DAC fed from it ("PCM Source" DSP); here no firmware
 * is loaded, and the DAC is fed from the audio port's first channel ("PCM Source" ASPRX1). So nothing protects the
 * speakers: the level stays low (hakios_cs35l43_start's volume, below 0 dB, and the amplifier's gain).
 *
 *   prepare  the reset let go (high) after 2 ms low; the device and revision IDs read; the errata patch; the
 *            tree's boost peak current (4000 mA) and the data out's high impedance; the port: DSP_A, slots of
 *            32 bits, 24-bit words, the slot; the DAC from ASPRX1; 48 kHz; the PLL from the bit clock (6.144 MHz:
 *            0x28), the FS monitor (18, 33); the gain; the volume at its lowest
 *   start    only while the bit clock runs: the power-up patch, global enable, the port's RX1, the amplifier on;
 *            the volume to what is asked; the interrupt status read
 *   stop     the amplifier off, the power-down patch, global disable, the port off, "power-down done" waited for,
 *            and the reset held (low): as after the phone's own reset of these pins
 *
 * I2C is done by hand, as hakios.speaker.c does it for the POCO X5 Pro: a pin is pulled low or let go (and pulled
 * up), at 100 kHz at most; a register is a 32-bit address and a 32-bit value, both big endian (cs35l43-i2c.c).
 */
#include <kern/clock.h>
#include <kern/locks.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <pexpert/pexpert.h>
#include <sys/param.h>
#include <sys/systm.h>

/* (12377, 2026-11-24: ported from 16.5's bsd/dev/hakios.cs35l43.c as it is; called by sm8850_dsp.c) */
bool hakios_cs35l43_prepare(uint32_t gain);
bool hakios_cs35l43_start(int32_t volume);
void hakios_cs35l43_report(const char *when);
void hakios_cs35l43_volume(int32_t volume);
void hakios_cs35l43_stop(void);
void hakios_cs35l43_quiesce(void);
void hakios_cs35l43_earpiece(bool earpiece);                    /* (12-09 ims11, calls) */
bool hakios_cs35l43_start_only(int32_t volume, unsigned mask);

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern void loader_log_putc(char c);

#define TLMM_PHYS               0x0f100000UL
#define TLMM_SIZE               0x100000UL
#define GPIO_CFG(n)             (tlmm + 0x1000UL * (n))         /* [1:0] pull, [5:2] function, [8:6] drive, [9] output */
#define GPIO_IO(n)              (tlmm + 0x1000UL * (n) + 4)     /* bit 0 in, bit 1 out */
#define PULL_UP                 3u
#define SDA                     64
#define SCL                     65
#define SPEAKER_SWITCH          174

#define CS35L43_DEVID           0x0000
#define CS35L43_REVID           0x0004
#define CS35L43_TEST_KEY        0x0040
#define CS35L43_GLOBAL_ENABLES  0x2014
#define CS35L43_BLOCK_ENABLES   0x2018
#define CS35L43_REFCLK_INPUT    0x2C04
#define CS35L43_GLOBAL_SAMPLE_RATE 0x2C0C
#define CS35L43_FS_MON_0        0x2D10
#define CS35L43_BST_IPK_CTL     0x3808
#define CS35L43_VBST_CTL_2      0x3804
#define CS35L43_VBST_CTL_1      0x3800
#define CS35L43_BST_SFT_RAMP    0x380C
#define CS35L43_BST_COEFF       0x3810
#define CS35L43_BST_SLOPE_LBST  0x3814
#define CS35L43_BST_RSVD_1      0x3850
#define CS35L43_ASP_ENABLES1    0x4800
#define CS35L43_ASP_CONTROL2    0x4808
#define CS35L43_ASP_CONTROL3    0x480C
#define CS35L43_ASP_FRAME_CONTROL5 0x4820
#define CS35L43_ASP_DATA_CONTROL5 0x4840
#define CS35L43_DACPCM1_INPUT   0x4C00
#define CS35L43_AMP_CTRL        0x6000
#define CS35L43_AMP_GAIN        0x6C04
#define CS35L43_TST_DAC_MSM_CONFIG 0x7404
#define CS35L43_IRQ1_STATUS     0x10004
#define CS35L43_IRQ1_EINT_1     0x10010
#define CS35L43_MSM_PDN_DONE    (1u << 16)
#define CS35L43_HALO_BASE       0x2B80000       /* CS35L43_DSP1_CLOCK_FREQ: the core's registers (cs_dsp.c's HALO_*) */
#define CS35L43_INPUT_ASPRX1    0x08
#define CS35L43_VOLUME_LOWEST   0x391u          /* -111 dB: the control's minimum (0.125 dB a step, signed) */

struct amplifier {
	const char *name;
	uint8_t address;
	unsigned reset, slot, slot2;
	bool found;
};

static struct amplifier amplifiers[2] = {
	{ "T", 0x42, 54, 0, 2, false },
	{ "B", 0x40, 10, 1, 4, false },
};

static vm_offset_t tlmm;
static bool fault;                      /* a byte nobody acknowledged, or a value that did not read back */
static bool option_dump;                /* hakios_cs35l43_report() with the registers that decide the power-up (boot-arg
                                         * amp_dump=1; slow: ~30 registers by hand, which stalls the samples' loop) */

static int say(const char *format, ...) __printflike(1, 2);

static int
say(const char *format, ...)
{
	char line[300];
	va_list list;
	int length;

	va_start(list, format);
	length = vsnprintf(line, sizeof(line), format, list);
	va_end(list);
	for (const char *c = line; *c != 0; c++) {
		loader_log_putc(*c);
	}
	printf("%s", line);
	return length;
}

static uint32_t __attribute__((noinline))
rd(vm_offset_t address)
{
	uint32_t value;

	__asm__ volatile ("ldr %w0, [%1]" : "=r" (value) : "r" (address) : "memory");
	return value;
}

static void __attribute__((noinline))
wr(vm_offset_t address, uint32_t value)
{
	__asm__ volatile ("str %w0, [%1]" : : "r" (value), "r" (address) : "memory");
}

static void
spin_us(uint32_t us)
{
	uint64_t end, now;

	clock_interval_to_deadline(us, NSEC_PER_USEC, &end);
	do {
		now = mach_absolute_time();
	} while (now < end);
}

static void
wait_ms(uint32_t ms)
{
	delay_for_interval(ms, NSEC_PER_MSEC);
}

/* ---- I2C by hand: a pin driven low (output, 0) or let go (input, pulled up) ------------------------------ */

static void
half_bit(void)
{
	spin_us(5);
}

static void
line(unsigned pin, bool high)
{
	wr(GPIO_IO(pin), 0);
	wr(GPIO_CFG(pin), PULL_UP | 1u << 6 | (high ? 0 : 1u << 9));
}

static bool
level(unsigned pin)
{
	return rd(GPIO_IO(pin)) & 1;
}

static void
clock_high(void)
{
	line(SCL, true);
	for (int i = 0; i < 1000 && !level(SCL); i++) {
		spin_us(1);             /* (a device may hold the clock low) */
	}
	half_bit();
}

static void
start(void)
{
	line(SDA, true);
	clock_high();
	line(SDA, false);
	half_bit();
	line(SCL, false);
	half_bit();
}

static void
stop(void)
{
	line(SDA, false);
	half_bit();
	clock_high();
	line(SDA, true);
	half_bit();
}

static bool
put_byte(uint8_t byte)
{
	bool acked;

	for (int bit = 7; bit >= 0; bit--) {
		line(SDA, (byte >> bit) & 1);
		half_bit();
		clock_high();
		line(SCL, false);
	}
	line(SDA, true);
	half_bit();
	clock_high();
	acked = !level(SDA);
	line(SCL, false);
	half_bit();
	return acked;
}

static uint8_t
get_byte(bool more)
{
	uint8_t byte = 0;

	line(SDA, true);
	for (int bit = 7; bit >= 0; bit--) {
		half_bit();
		clock_high();
		byte = (uint8_t)(byte << 1 | level(SDA));
		line(SCL, false);
	}
	line(SDA, !more);
	half_bit();
	clock_high();
	line(SCL, false);
	line(SDA, true);
	half_bit();
	return byte;
}

static bool
put_word(uint32_t word)
{
	return put_byte((uint8_t)(word >> 24)) && put_byte((uint8_t)(word >> 16)) && put_byte((uint8_t)(word >> 8)) &&
	       put_byte((uint8_t)word);
}

/* one transaction at a time on the two pins: the amplifiers' and the haptics' (CS40L26, below) share them */
static LCK_GRP_DECLARE(cs_bus_group, "hakios-cs-i2c");
static LCK_MTX_DECLARE(cs_bus_lock, &cs_bus_group);

static bool
reg_read(const struct amplifier *a, uint32_t reg, uint32_t *value)
{
	bool ok;

	lck_mtx_lock(&cs_bus_lock);
	start();
	ok = put_byte((uint8_t)(a->address << 1)) && put_word(reg);
	if (ok) {
		start();
		ok = put_byte((uint8_t)(a->address << 1 | 1));
	}
	if (ok) {
		*value = (uint32_t)get_byte(true) << 24;
		*value |= (uint32_t)get_byte(true) << 16;
		*value |= (uint32_t)get_byte(true) << 8;
		*value |= get_byte(false);
	}
	stop();
	lck_mtx_unlock(&cs_bus_lock);
	if (!ok) {
		say("cs35l43: %s (%#x): register %#x NOT READ: nobody acknowledged\n", a->name, a->address, reg);
		fault = true;
	}
	return ok;
}

static bool
reg_write(const struct amplifier *a, uint32_t reg, uint32_t value)
{
	bool ok;

	lck_mtx_lock(&cs_bus_lock);
	start();
	ok = put_byte((uint8_t)(a->address << 1)) && put_word(reg) && put_word(value);
	stop();
	lck_mtx_unlock(&cs_bus_lock);
	if (!ok) {
		say("cs35l43: %s (%#x): register %#x NOT WRITTEN (%#x): nobody acknowledged\n", a->name, a->address, reg, value);
		fault = true;
	}
	return ok;
}

static bool
reg_update(const struct amplifier *a, uint32_t reg, uint32_t mask, uint32_t value)
{
	uint32_t old = 0, now = 0;

	if (!reg_read(a, reg, &old) || !reg_write(a, reg, (old & ~mask) | (value & mask))) {
		return false;
	}
	if (reg_read(a, reg, &now) && (now & mask) != (value & mask)) {
		say("cs35l43: %s: register %#x reads %#x after %#x was written into %#x: NOT TAKEN\n", a->name, reg, now,
		    value & mask, mask);
		fault = true;
		return false;
	}
	return true;
}

static void
test_key_write(const struct amplifier *a, uint32_t reg, uint32_t value)
{
	/* (cs35l43_pup_patch / pdn_patch: the test registers unlocked, the one written, locked again) */
	reg_write(a, CS35L43_TEST_KEY, 0x55);
	reg_write(a, CS35L43_TEST_KEY, 0xAA);
	reg_write(a, reg, value);
	reg_write(a, CS35L43_TEST_KEY, 0xCC);
	reg_write(a, CS35L43_TEST_KEY, 0x33);
}

static void
bus_pins(void)
{
	if (tlmm == 0) {
		tlmm = ml_io_map(TLMM_PHYS, TLMM_SIZE);
	}
	line(SDA, true);
	line(SCL, true);
}

/*
 * ---- the haptics: Cirrus Logic CS40L26A ----------------------------------------------------------------
 * The phone's vibration motor's driver (dt: cs40l26@43 on this bus, reset-gpios TLMM 9 active low, interrupt
 * TLMM 80, not used). Out of reset its DSP runs its ROM firmware, which plays its own effects when told in its
 * mailbox (Cirrus's cs40l26.h: DSP_VIRTUAL1_MBOX_1 0x13020; ROM effects 0x01800000 + n, n < 0x27; the buzz
 * generator 0x01800080 + n; stop 0x05000000; PREVENT_HIBER 0x02000003): no firmware of Android's is loaded.
 */
#define CS40L26_DEVID           0x0
#define CS40L26_REVID           0x4
#define CS40L26_DEVID_A         0x40A260
#define CS40L26_MBOX            0x13020
#define CS40L26_PREVENT_HIBER   0x02000003u

static struct amplifier haptics = { "haptics", 0x43, 9, 0, 0, false };

/* reset released, the chip asked who it is, kept awake: true when it answers as a CS40L26 */
bool hakios_cs40l26_up(void);
bool hakios_cs40l26_mbox(uint32_t command);

bool
hakios_cs40l26_up(void)
{
	uint32_t id = 0, rev = 0;

	bus_pins();
	if (!haptics.found) {
		wr(GPIO_IO(haptics.reset), 0);
		wr(GPIO_CFG(haptics.reset), 7u << 6 | 1u << 9);        /* output, 16 mA, no pull: low = reset */
		wait_ms(2);
		wr(GPIO_IO(haptics.reset), 2);                          /* released */
		wait_ms(20);                                            /* (its ROM firmware boots) */
	}
	if (!reg_read(&haptics, CS40L26_DEVID, &id) || !reg_read(&haptics, CS40L26_REVID, &rev)) {
		say("cs40l26: the haptics chip does not answer at %#x\n", haptics.address);
		return false;
	}
	/* (this phone's says 0x40A270 revision 0xB2: the CS40L27, the same family, mailbox and ROM effects) */
	say("cs40l26: the haptics chip: device %#x revision %#x%s\n", id, rev, id == CS40L26_DEVID_A || id == 0x40A270 ? "" :
	    " (NOT a CS40L26/27: left alone)");
	if (id != CS40L26_DEVID_A && id != 0x40A270) {
		return false;
	}
	haptics.found = true;
	return hakios_cs40l26_mbox(CS40L26_PREVENT_HIBER);
}

bool
hakios_cs40l26_mbox(uint32_t command)
{
	return haptics.found && reg_write(&haptics, CS40L26_MBOX, command);
}

/*
 * (board/haptic_cs40l26.c) One of the haptics chip's registers, read or written by itself: under the bus's lock as
 * the amplifiers' are, the pins taken as GPIOs the first time, and without the amplifiers' fault flag or their
 * "found" (whether the haptics answered is that driver's to judge). false: nobody acknowledged.
 */
bool hakios_cs40l26_read(uint32_t reg, uint32_t *value);
bool hakios_cs40l26_write(uint32_t reg, uint32_t value);

static bool haptics_bus_taken;

/* (under cs_bus_lock) */
static void
haptics_bus(void)
{
	if (tlmm == 0) {
		tlmm = ml_io_map(TLMM_PHYS, TLMM_SIZE);
	}
	if (!haptics_bus_taken) {
		line(SDA, true);
		line(SCL, true);
		haptics_bus_taken = true;
	}
}

bool
hakios_cs40l26_read(uint32_t reg, uint32_t *value)
{
	uint32_t got = 0;
	bool ok;

	lck_mtx_lock(&cs_bus_lock);
	haptics_bus();
	start();
	ok = put_byte((uint8_t)(haptics.address << 1)) && put_word(reg);
	if (ok) {
		start();
		ok = put_byte((uint8_t)(haptics.address << 1 | 1));
	}
	if (ok) {
		got = (uint32_t)get_byte(true) << 24;
		got |= (uint32_t)get_byte(true) << 16;
		got |= (uint32_t)get_byte(true) << 8;
		got |= get_byte(false);
	}
	stop();
	lck_mtx_unlock(&cs_bus_lock);
	if (ok) {
		*value = got;
	}
	return ok;
}

bool
hakios_cs40l26_write(uint32_t reg, uint32_t value)
{
	bool ok;

	lck_mtx_lock(&cs_bus_lock);
	haptics_bus();
	start();
	ok = put_byte((uint8_t)(haptics.address << 1)) && put_word(reg) && put_word(value);
	stop();
	lck_mtx_unlock(&cs_bus_lock);
	return ok;
}

/* ---- the amplifiers ----------------------------------------------------------------------------------- */

bool
hakios_cs35l43_prepare(uint32_t gain)
{
	unsigned found = 0;
	uint32_t boost_mv = 11000;

	{
		uint32_t dump = 0;

		option_dump = PE_parse_boot_argn("amp_dump", &dump, sizeof(dump)) && dump != 0;
	}
	PE_parse_boot_argn("spk_boost", &boost_mv, sizeof(boost_mv));
	fault = false;
	bus_pins();
	say("cs35l43: the bus's pins before: data %u clock %u (both should be high: pulled up)\n", level(SDA), level(SCL));
	/*
	 * the top amplifier's output to the SPEAKER, not the earpiece: GPIO 174 HIGH. (12-10 ims13: it was LOW here, which is
	 * the EARPIECE -- HyperOS read live: high at rest and for music, low in a call; Cirrus' "Enable RCV Pin Control"
	 * 1 = rcv_gpio_high = Xiaomi's default, 0 = rcv_gpio_low = their "handset" path. iOS's top channel had been
	 * playing through the earpiece: todo item 18, "volume too low".)
	 */
	wr(GPIO_IO(SPEAKER_SWITCH), 2);
	wr(GPIO_CFG(SPEAKER_SWITCH), PULL_UP | 0u << 6 | 1u << 9);
	for (unsigned i = 0; i < 2; i++) {
		struct amplifier *a = &amplifiers[i];

		wr(GPIO_IO(a->reset), 0);
		wr(GPIO_CFG(a->reset), 7u << 6 | 1u << 9);      /* output, 16 mA, no pull: low */
	}
	wait_ms(2);
	for (unsigned i = 0; i < 2; i++) {
		wr(GPIO_IO(amplifiers[i].reset), 2);            /* high: out of reset */
	}
	wait_ms(5);
	for (unsigned i = 0; i < 2; i++) {
		struct amplifier *a = &amplifiers[i];
		uint32_t devid = 0, revid = 0;

		fault = false;
		if (!reg_read(a, CS35L43_DEVID, &devid) || !reg_read(a, CS35L43_REVID, &revid)) {
			continue;
		}
		say("cs35l43: %s (%#x): device %#x, revision %#x\n", a->name, a->address, devid, revid);
		/*
		 * the amplifier's own core (Halo, at 0x2B80000) runs its ROM out of reset and says so in its mailbox
		 * (interrupt 1's bit 31, "virtual 2 mailbox written"); the driver acknowledges that and stops the core
		 * (cs35l43_probe, cs35l43_dsp_init -> cs_dsp_stop: the watchdog off, CORE_EN off, a soft reset of the core)
		 * before anything else. Left running, the amplifier never finished powering up (2026-10-31).
		 */
		{
			uint32_t core = 0, wdt = 0, after = 0;

			/* (written, not read back as reg_update does: the soft reset's bit clears itself) */
			reg_read(a, CS35L43_HALO_BASE + 0x41000, &core);
			reg_read(a, CS35L43_HALO_BASE + 0x47000, &wdt);
			reg_write(a, CS35L43_IRQ1_EINT_1, 1u << 31);
			reg_write(a, CS35L43_HALO_BASE + 0x47000, wdt & ~1u);
			reg_write(a, CS35L43_HALO_BASE + 0x41000, core & ~1u);
			reg_write(a, CS35L43_HALO_BASE + 0x10, 1);
			wait_ms(1);
			reg_read(a, CS35L43_HALO_BASE + 0x41000, &after);
			say("cs35l43: %s: its core stopped (control %#x -> %#x, watchdog %#x)\n", a->name, core, after, wdt);
		}
		/* the errata patch (cs35l43_errata_patch) */
		reg_write(a, CS35L43_TST_DAC_MSM_CONFIG, 0x11330000);
		reg_write(a, CS35L43_BST_RSVD_1, 0x50000802);
		/* the tree's: cirrus,bst-ipk-ma 4000 -> (4000 - 1600) / 50 + 0x10; cirrus,asp-sdout-hiz 3 */
		reg_update(a, CS35L43_BST_IPK_CTL, 0x7f, 0x40);
		/*
		 * No boost: the output stage from the battery as it is (BLOCK_ENABLES' BST_EN 1, bypass), the boost's
		 * control fixed rather than class H (VBST_CTL_2's BST_CTL_SEL 0). Android runs the boost with class H
		 * tracking, whose target the amplifier's DSP firmware works out; with no firmware the power-up never
		 * finished (VBST_CTL_2 read 1, 2026-10-31). Less loud at the most, and gentler on unprotected speakers.
		 */
		reg_update(a, CS35L43_VBST_CTL_2, 0x3, 0);
		/*
		 * (2026-12-11 vol1, owner: "too quiet on iOS") HyperOS read live (hos-speaker-1211, music/speakerphone/earpiece
		 * alike): BLOCK_ENABLES BST_EN 2 (the boost ON), VBST_CTL_1 0xaa (11 V), its loop 0x380C 3 / 0x3810 0x2424 /
		 * 0x3814 0x7500, the same gain (18 dB) and volume (0 dB) as ours. In bypass our peaks clip at the battery's
		 * ~3.8 V, about 9 dB under Android's. The 10-31 failure was class H (VBST_CTL_2 1, which needs the firmware);
		 * here the boost is FIXED (BST_CTL_SEL 0, the target from VBST_CTL_1). spk_boost=MV (2550..11000, default
		 * 11000 = HyperOS's top) or spk_boost=0: bypass, as before. The guard's limits were always reckoned from
		 * Android's (boosted) level, so they hold as they are.
		 */
		if (boost_mv != 0) {
			uint32_t code = (MIN(MAX(boost_mv, 2550u), 11000u) - 2550u) / 50u + 1u;

			reg_update(a, CS35L43_VBST_CTL_1, 0xff, code);
			reg_update(a, CS35L43_BST_SFT_RAMP, 0x3, 3);
			reg_write(a, CS35L43_BST_COEFF, 0x2424);
			reg_write(a, CS35L43_BST_SLOPE_LBST, 0x7500);
			reg_update(a, CS35L43_BLOCK_ENABLES, 0x3u << 4, 2u << 4);
		} else {
			reg_update(a, CS35L43_BLOCK_ENABLES, 0x3u << 4, 1u << 4);
		}
		reg_update(a, CS35L43_ASP_CONTROL3, 0x3, 0x3);
		/* the port: DSP_A (format 0), clocks not inverted, slots of 32 bits both ways; words of 24 bits */
		reg_update(a, CS35L43_ASP_CONTROL2, 0xFFFF0700u | 1u << 6 | 1u << 2, 32u << 24 | 32u << 16);
		reg_update(a, CS35L43_ASP_DATA_CONTROL5, 0x3f, 24);
		reg_update(a, CS35L43_ASP_FRAME_CONTROL5, 0x3f3f, a->slot | a->slot2 << 8);
		reg_update(a, CS35L43_DACPCM1_INPUT, 0x3f, CS35L43_INPUT_ASPRX1);
		reg_update(a, CS35L43_GLOBAL_SAMPLE_RATE, 0x1f, 0x03);
		/* the PLL from the bit clock (cs35l43_pll_config: open loop, frequency, reference off, source, closed, on) */
		reg_update(a, CS35L43_REFCLK_INPUT, 1u << 11, 1u << 11);
		reg_update(a, CS35L43_REFCLK_INPUT, 0x3fu << 5, 0x28u << 5);
		reg_update(a, CS35L43_REFCLK_INPUT, 1u << 4, 0);
		reg_update(a, CS35L43_REFCLK_INPUT, 0x7, 0);
		reg_update(a, CS35L43_REFCLK_INPUT, 1u << 11, 0);
		reg_update(a, CS35L43_REFCLK_INPUT, 1u << 4, 1u << 4);
		reg_write(a, CS35L43_FS_MON_0, 18 | 33u << 12);
		reg_update(a, CS35L43_AMP_GAIN, 0x1fu << 5, MIN(gain, 20u) << 5);
		/* the volume at its lowest, the soft ramp 4 ms */
		reg_update(a, CS35L43_AMP_CTRL, 0x7ffu << 3 | 7u, CS35L43_VOLUME_LOWEST << 3 | 4u);
		a->found = !fault;
		found += a->found;
		say("cs35l43: %s: %s, %s\n", a->name, a->found ? "SET UP (powered down, the DAC from slot RX1)" : "NOT SET UP",
		    boost_mv != 0 ? "boost ON (fixed)" : "boost bypassed (spk_boost=0)");
	}
	return found == 2;
}

/* volume: eighths of a dB, at most 0 (the DSP's samples as they are); only while the bit clock runs */
bool
hakios_cs35l43_start(int32_t volume)
{
	return hakios_cs35l43_start_only(volume, 3);
}

/*
 * (12-09 ims11, calls) the top amplifier's output to the earpiece (true; Android's "handset" path: "T Enable RCV Pin
 * Control" 0) or back to the top speaker (false); after hakios_cs35l43_prepare, which sets the speaker
 */
void
hakios_cs35l43_earpiece(bool earpiece)
{
	if (tlmm == 0) {
		return;
	}
	wr(GPIO_IO(SPEAKER_SWITCH), earpiece ? 0 : 2);   /* (12-10 ims13: LOW = the earpiece, HIGH = the speaker; was swapped) */
	say("cs35l43: the top amplifier's output: %s\n", earpiece ? "THE EARPIECE" : "the top speaker");
}

/* (12-09 ims11) as hakios_cs35l43_start, only the amplifiers of mask (bit 0: T, the top one; bit 1: B) */
bool
hakios_cs35l43_start_only(int32_t volume, unsigned mask)
{
	uint32_t vol = (uint32_t)MIN(volume, 0) & 0x7ffu;

	for (unsigned i = 0; i < 2; i++) {
		struct amplifier *a = &amplifiers[i];
		uint32_t status = 0, eint = 0;

		if (!a->found || !(mask & 1u << i)) {
			continue;
		}
		test_key_write(a, 0x2084, 0x000F1AA0);
		reg_write(a, CS35L43_GLOBAL_ENABLES, 1);
		reg_update(a, CS35L43_ASP_ENABLES1, 1u << 16, 1u << 16);
		reg_update(a, CS35L43_BLOCK_ENABLES, 1, 1);
		reg_update(a, CS35L43_AMP_CTRL, 0x7ffu << 3, vol << 3);
		reg_read(a, CS35L43_IRQ1_STATUS, &status);
		reg_read(a, CS35L43_IRQ1_EINT_1, &eint);
		say("cs35l43: %s: ON at %d/8 dB; interrupt status %#x, latched %#x\n", a->name, (int)volume, status, eint);
	}
	wait_ms(20);
	hakios_cs35l43_report("20 ms after the start");
	return !fault;
}

/*
 * How each amplifier is: the latched interrupts (1: bit 17 power-up done, 16 power-down done, 27 amplifier error,
 * 26 temperature, 22/21/20 boost short / under-voltage / over-voltage; 2: bit 0 PLL locked, 3 PLL unlocked), the
 * live ones of 2, the power management's and the global status
 */
void
hakios_cs35l43_report(const char *when)
{
	for (unsigned i = 0; i < 2; i++) {
		struct amplifier *a = &amplifiers[i];
		uint32_t e1 = 0, e2 = 0, s2 = 0, pwr = 0, global = 0;

		if (!a->found) {
			continue;
		}
		reg_read(a, CS35L43_IRQ1_EINT_1, &e1);
		reg_read(a, CS35L43_IRQ1_EINT_1 + 4, &e2);
		reg_read(a, 0x10094, &s2);
		reg_read(a, 0x290C, &pwr);
		reg_read(a, 0x2028, &global);
		say("cs35l43: %s, %s: latched %#x (power-up %s%s), %#x (PLL %s%s), live %#x; power %#x, global %#x\n", a->name,
		    when, e1, e1 & (1u << 17) ? "DONE" : "not done", e1 & (0x1fu << 20 | 3u << 26) ? ", AN ERROR" : "", e2,
		    e2 & 1 ? "LOCKED" : "NOT LOCKED", e2 & 8 ? ", UNLOCKED since" : "", s2, pwr, global);
		if (option_dump) {
			static const struct { uint32_t reg; const char *name; } regs[] = {
				{ 0x2014, "GLOBAL_EN" }, { 0x2018, "BLOCK_EN" }, { 0x201C, "BLOCK_EN2" }, { 0x2034, "ERR_RLS" },
				{ 0x2C04, "REFCLK" }, { 0x2C0C, "FS" }, { 0x2D10, "FS_MON" }, { 0x3800, "VBST1" }, { 0x3804, "VBST2" },
				{ 0x4800, "ASP_EN" }, { 0x4808, "ASP_C2" }, { 0x4820, "ASP_F5" }, { 0x4840, "ASP_D5" },
				{ 0x4C00, "DACPCM1" }, { 0x6000, "AMP_CTRL" }, { 0x6C04, "AMP_GAIN" }, { 0x7400, "DAC_MSM" },
				{ 0x10010, "EINT1" }, { 0x10014, "EINT2" }, { 0x10018, "EINT3" }, { 0x1001C, "EINT4" },
				{ 0x10020, "EINT5" }, { 0x10090, "STS1" }, { 0x10094, "STS2" }, { 0x10098, "STS3" },
				{ 0x1009C, "STS4" }, { 0x100A0, "STS5" },
			};
			char line[400];
			int at = 0;

			for (unsigned r = 0; r < sizeof(regs) / sizeof(regs[0]); r++) {
				uint32_t v = 0;

				reg_read(a, regs[r].reg, &v);
				at += snprintf(line + at, sizeof(line) - (size_t)at, " %s=%x", regs[r].name, v);
				if (at > 300 || r + 1 == sizeof(regs) / sizeof(regs[0])) {
					say("cs35l43: %s:%s\n", a->name, line);
					at = 0;
				}
			}
		}
	}
}

/* while on: the volume, eighths of a dB, at most 0 (the soft ramp, 4 ms, takes it there) */
void
hakios_cs35l43_volume(int32_t volume)
{
	uint32_t vol = (uint32_t)MAX(MIN(volume, 0), -(int32_t)(0x800u - CS35L43_VOLUME_LOWEST)) & 0x7ffu;

	for (unsigned i = 0; i < 2; i++) {
		if (amplifiers[i].found) {
			reg_update(&amplifiers[i], CS35L43_AMP_CTRL, 0x7ffu << 3, vol << 3);
		}
	}
}

static void
stop_one(struct amplifier *a)
{
	uint32_t eint = 0;
	bool done = false;

	reg_update(a, CS35L43_AMP_CTRL, 0x7ffu << 3, CS35L43_VOLUME_LOWEST << 3);
	wait_ms(5);
	reg_update(a, CS35L43_BLOCK_ENABLES, 1, 0);
	test_key_write(a, 0x2084, 0x000F1AA3);
	wait_ms(1);
	reg_write(a, CS35L43_GLOBAL_ENABLES, 0);
	reg_write(a, CS35L43_ASP_ENABLES1, 0);
	for (int n = 0; n < 100 && !done; n++) {
		done = reg_read(a, CS35L43_IRQ1_EINT_1, &eint) && (eint & CS35L43_MSM_PDN_DONE);
		wait_ms(1);
	}
	reg_write(a, CS35L43_IRQ1_EINT_1, CS35L43_MSM_PDN_DONE);
	say("cs35l43: %s: off (power-down %s)\n", a->name, done ? "done" : "NOT SEEN DONE");
}

void
hakios_cs35l43_stop(void)
{
	for (unsigned i = 0; i < 2; i++) {
		if (amplifiers[i].found) {
			stop_one(&amplifiers[i]);
		}
	}
	hakios_cs35l43_quiesce();
}

/*
 * (2026-12-11, calls1c) the call's SPEAKERPHONE, from HyperOS read live in a voicemail call (work/ims-1205/
 * hos-speaker-1211, earpiece vs speaker): GPIO 174 HIGH (the top amplifier on the top speaker), the top amplifier's gain
 * 13 -> 18 dB, and the BOTTOM amplifier ON ("B AMP Enable Switch" On). (HyperOS also runs both amplifiers' own DSP --
 * speaker protection, "Delta Select" voice -- not loaded here, as for music.) Our voice graph's channel is the top's slot:
 * the bottom one takes the same slot while on speaker, its own (slot 1) again after. ear_gain: the earpiece's gain (dB).
 * Owner 12-11: GPIO alone = "the button works but the sound doesn't change".
 */
void hakios_cs35l43_speakerphone(bool on, int32_t volume, uint32_t ear_gain);
void
hakios_cs35l43_speakerphone(bool on, int32_t volume, uint32_t ear_gain)
{
	struct amplifier *t = &amplifiers[0], *b = &amplifiers[1];

	hakios_cs35l43_earpiece(!on);
	if (t->found) {
		reg_update(t, CS35L43_AMP_GAIN, 0x1fu << 5, (on ? 18u : MIN(ear_gain, 20u)) << 5);
	}
	if (!b->found) {
		say("cs35l43: speakerphone %s: no bottom amplifier\n", on ? "on" : "off");
		return;
	}
	if (on) {
		reg_update(b, CS35L43_ASP_FRAME_CONTROL5, 0x3f3f, t->slot | b->slot2 << 8);
		reg_update(b, CS35L43_AMP_GAIN, 0x1fu << 5, 18u << 5);
		(void)hakios_cs35l43_start_only(volume, 2);
	} else {
		stop_one(b);
		reg_update(b, CS35L43_ASP_FRAME_CONTROL5, 0x3f3f, b->slot | b->slot2 << 8);
		reg_update(b, CS35L43_AMP_GAIN, 0x1fu << 5, MIN(ear_gain, 20u) << 5);
	}
	say("cs35l43: speakerphone %s (top %u dB%s)\n", on ? "ON" : "off", on ? 18u : MIN(ear_gain, 20u),
	    on ? ", the bottom amplifier on the top's slot" : ", the bottom amplifier off");
}

/* at once, without I2C or sleeping (also on a panic's way out): both held in reset */
void
hakios_cs35l43_quiesce(void)
{
	if (tlmm == 0) {
		return;
	}
	for (unsigned i = 0; i < 2; i++) {
		wr(GPIO_IO(amplifiers[i].reset), 0);
		amplifiers[i].found = false;
	}
}
