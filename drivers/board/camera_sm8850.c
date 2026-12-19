/*
 * camera_sm8850.c (popsicle, 2026-11-24): the Xiaomi 17 Pro Max's four cameras (SM8850) on upstream's 12377 kernel,
 * made by port-cam8-27.py from our iOS 16.5 driver hakios.cam8.c, the hardware sequencing unchanged. Board feature
 * "camera-sm8850"; boot-arg cam8=N as below, or cam=5 (= cam8=7: /dev/hakios-camera for Darwin). Edit the script,
 * not this file.
 */
/*
 * The cameras of the Xiaomi 17 Pro Max (popsicle, SM8850), first steps (2026-11-12). Boot-arg cam8=N:
 *
 *   cam8=1  a look, reading only: the sensors' pins, GCC's three camera branches, the command database's addresses of
 *           the supplies; the MCLK clock controller's registers only if its bus clock (GCC 0xa0004) is found running
 *   cam8=2  ... and each OV50M sensor (the front one, then the ultra-wide one) powered up as its module file says, its
 *           MCLK started, its chip ID read over its I2C bus driven by hand, and powered down again
 *   cam8=3  the IFE-lite path's clocks and its blocks' version registers (no sensor unless cam8_sensors=1)
 *   cam8=4  ... and one run of the test pattern generator through CSID-lite 0 / IFE-lite 0 into memory (see "stages 3 / 4")
 *   cam8=5  ... instead the front OV50M streaming (Android's table) through CSIPHY 4 / CSID-lite 0 / IFE-lite 0 into 15 MB,
 *           then a 64 x 48 brightness picture of the frame as "cam8: thumb NN:" hex lines (see "stage 5")
 *
 * Boot-args: cam8_delay=S (seconds after the start before anything, default 45: early RPMh votes have ended systems),
 * cam8_only=1|2 (the front / the ultra-wide only), cam8_keep=1 (the last sensor left powered), cam8_sensors=0|1 (the
 * sensors at levels 3 / 4, default 0).
 *
 * Every number is this phone's: Android's device tree (logs/android-cam/cam-dt.tar: cam-sensor1 / cam-sensor2 on the I2C
 * buses i2c@884000 / i2c@880000 of QUP 2, their supplies, pins, MCLKs), the module files
 * (com.qti.sensormodule.popsicle_ofilm_ov50m_{front,ultra}_i.bin, read by work/cam-scripts/modinfo.py: slave 0x20 / 0x6c,
 * chip ID 0x504d at the 16-bit register 0x300b, the power sequences), Linux's pinctrl-kaanapali.c (cam_asc_mclk2 = gpio91
 * function 1, cam_asc_mclk4 = gpio93 function 1) and gcc-kaanapali.c (always-on branches 0xa0004 cam_bist_mclk_ahb,
 * 0x26004 camera_ahb, 0x2603c camera_xo). The MCLK controller's layout (MCLKn: RCG at 0x4000 + 0x1c n, branch 0x18
 * after) is the SM8750's (superboyyy/hakios-arm64e-dada's hakios_dada_camera.c) -- checked here before it is used.
 *
 *   front (cam-sensor1)   I2C gpio4 data, gpio5 clock; address 0x10; reset gpio7; MCLK4 on gpio93
 *                         VAF L14B 2.832 V, VANA L3M 2.8 V, VIO L5M 1.8 V (+ camera_iovdd_ldo 1.2 V fed by it), VDIG L1M 1.1 V
 *   ultra (cam-sensor2)   I2C gpio0 data, gpio1 clock; address 0x36; reset gpio3; MCLK2 on gpio91
 *                         VAF L7M 2.832 V, VANA L6M 2.8 V, VIO L5M 1.8 V, VDIG L2M 1.1 V
 *   both                  BOB2 3.296 V first (left on afterwards)
 *   power-up              reset low; BOB2, 2 ms; VAF, 1 ms; VANA, 1 ms; VIO, 1 ms; (1.2 V), 1 ms; VDIG, 1 ms; MCLK
 *                         19.2 MHz, 1 ms; reset high, 10 ms
 *   power-down            MCLK off, 1 ms; reset low, 1 ms; VDIG, VIO, VANA, VAF off, 1 ms each
 *
 * Nothing here touches storage. Everything goes to the loader's log ("cam8: ...").
 */
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <mach/vm_param.h>
#include <pexpert/pexpert.h>
#include <sys/systm.h>
#include <sys/conf.h>
#include <sys/errno.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <miscfs/devfs/devfs.h>
#include <vm/vm_kern.h>
#include <vm/vm_kern_xnu.h>          /* (12377: kmem_alloc, KMA_*) */
#include <stdarg.h>
#include <sys/board/camera.h>       /* (12377) /dev/hakios-camera's interface, shared with components/camera */

#include "board.h"                  /* (12377) hakios_board_has: the board's "camera-sm8850" */

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern void loader_log_line(const char *line);
extern uint64_t kvtophys(vm_offset_t va);
extern void flush_dcache64(addr64_t addr, unsigned count, int phys);
extern bool hakios_touch_smmu_share(uint64_t iova, uint64_t l3, uint32_t *bank);
extern lck_mtx_t hakios_rsc_lock;            /* RPMh's sequencer, shared with the DSPs' drivers */

#define TLMM_PHYS               0x0f100000UL
#define TLMM_SIZE               0x100000UL
#define GCC_PHYS                0x00100000UL
#define GCC_SIZE                0x000b0000UL
#define MCLKCC_PHYS             0x01760000UL
#define MCLKCC_SIZE             0x6000UL
#define CMD_DB_PHYS             0x81c60000UL
#define CMD_DB_SIZE             0x20000UL
#define RSC_PHYS                0x18920000UL    /* apps_rsc drv-2 (as hakios.pcie.c) */
#define RSC_SIZE                0x10000UL

#define GCC_CAM_BIST_MCLK_AHB   0xa0004
#define GCC_CAMERA_AHB          0x26004
#define GCC_CAMERA_XO           0x2603c

#define CFG_PULL_UP             3u
#define CFG_FUNC(f)             ((uint32_t)(f) << 2)
#define CFG_DRIVE(ma)           ((uint32_t)((ma) / 2 - 1) << 6)
#define CFG_OUTPUT              (1u << 9)
#define CFG_EGPIO_PRESENT       (1u << 11)
#define CFG_EGPIO_ENABLE        (1u << 12)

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

struct supply {
	const char *what, *name;        /* the module file's kind, the command database's name ("GPIO": gpio below) */
	uint32_t mv;                    /* 0: the voltage is not written */
	bool ldo;
	uint32_t after_ms;
	unsigned gpio;                  /* a gpio-regulator's enable pin (active high) */
	bool stay;                      /* never voted off (BOB: others hang on it) */
};

struct sensor {
	const char *name;
	unsigned sda, scl, reset, mclk_pin, mclk;
	uint8_t address;
	struct supply up[9];            /* in the power-up's order; the power-down goes back through them */
	uint32_t reset_ms;              /* after the reset's release (0: 10 ms) */
};

/*
 * 0, 1: the OV50Ms on QUP I2C pins. 2, 3 (11-13): the back wide STX9500U (cci0 master 1: gpio111 / 112) and the tele
 * S5KGN8 (cci0 master 0: gpio109 / 110), their CCI pins driven by hand as the QUP ones; supplies from popsicle's dt
 * (cam-sensor0 / cam-sensor3: gpio-regulator@1 gpio181 camera_wide_avdd 2.8 V, @2 gpio116 wide_avdd1 1.8 V, @3 gpio160
 * wide_afvdd 3.308 V, @5 gpio113 tele_avdd 2.2 V; regulator-1v2 iovdd is fixed, fed from VIO) in HyperOS's power-up
 * order (BOB first, VAF ... VDIG, CUSTOM1, MCLK, reset).
 */
static const struct sensor sensors[] = {
	{ "front OV50M (cam-sensor1)", 4, 5, 7, 93, 4, 0x10, {
		  { "VAF", "L14B_E0", 2832, true, 1, 0, false }, { "VANA", "L3M_E1", 2800, true, 1, 0, false },
		  { "VIO", "L5M_E1", 1800, true, 2, 0, false }, { "VDIG", "L1M_E1", 1100, true, 1, 0, false }, { NULL, NULL, 0, false, 0, 0, false } }, 0 },
	{ "ultra-wide OV50M (cam-sensor2)", 0, 1, 3, 91, 2, 0x36, {
		  { "VAF", "L7M_E1", 2832, true, 1, 0, false }, { "VANA", "L6M_E1", 2800, true, 1, 0, false },
		  { "VIO", "L5M_E1", 1800, true, 2, 0, false }, { "VDIG", "L2M_E1", 1100, true, 1, 0, false }, { NULL, NULL, 0, false, 0, 0, false } }, 0 },
	{ "wide STX9500U (cam-sensor0)", 111, 112, 106, 94, 5, 0x10, {
		  { "BOB", "B1B_E0", 0, false, 1, 0, true }, { "VAF", "GPIO", 0, false, 10, 160, false },
		  { "VANA", "GPIO", 0, false, 2, 181, false }, { "VIO", "L5M_E1", 1800, true, 1, 0, false },
		  { "VDIG", "L18B_E0", 952, true, 1, 0, false }, { "CUSTOM1", "GPIO", 0, false, 1, 116, false },
		  { NULL, NULL, 0, false, 0, 0, false } }, 9 },
	{ "tele S5KGN8 (cam-sensor3)", 109, 110, 105, 92, 3, 0x2d, {
		  { "BOB", "B1B_E0", 0, false, 1, 0, true }, { "VAF", "L16B_E0", 3304, true, 5, 0, false },
		  { "CUSTOM2", "L2B_E0", 3304, true, 5, 0, false }, { "CUSTOM1", "L4M_E1", 1800, true, 1, 0, false },
		  { "VIO", "L5M_E1", 1800, true, 1, 0, false }, { "VDIG", "L1F_E0", 1080, true, 1, 0, false },
		  { "VANA", "GPIO", 0, false, 2, 113, false }, { NULL, NULL, 0, false, 0, 0, false } }, 14 },
};
#define CHIP_ID_REG             0x300b
#define CHIP_ID                 0x504d

static vm_offset_t tlmm, gcc, mclkcc, cmd_db, rsc;
static uint32_t level;
static bool mclkcc_usable;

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
us(uint32_t n)
{
	delay_for_interval(n, NSEC_PER_USEC);
}

static void
ms(uint32_t n)
{
	delay_for_interval(n, NSEC_PER_MSEC);
}

static void say(const char *format, ...) __printflike(1, 2);

static void
say(const char *format, ...)
{
	char line[200];
	va_list list;
	int n = snprintf(line, sizeof(line), "cam8: ");

	va_start(list, format);
	vsnprintf(line + n, sizeof(line) - (size_t)n, format, list);
	va_end(list);
	loader_log_line(line);
	printf("%s", line);
}

/* ---- pins ---- */

static vm_offset_t
pin(unsigned n)
{
	return tlmm + 0x1000UL * n;
}

static void
pin_cfg(unsigned n, uint32_t cfg)
{
	if (rd(pin(n)) & CFG_EGPIO_PRESENT) {
		cfg |= CFG_EGPIO_PRESENT | CFG_EGPIO_ENABLE;    /* an eGPIO pad: taken for the main processors */
	}
	wr(pin(n), cfg);
}

static void
pin_out(unsigned n, bool high)
{
	wr(pin(n) + 4, high ? 2 : 0);   /* the level first, so that the pin never drives the wrong one */
	pin_cfg(n, CFG_DRIVE(2) | CFG_OUTPUT);
}

/* ---- I2C by hand: a line pulled low, or let go (pulled up) ---- */

static unsigned sda_pin, scl_pin;

/*
 * (2026-12-03) half a bit's time, microseconds: 5 (about 100 kHz, as ever) unless boot-arg cam8_i2c_us=N says otherwise
 * -- the wide's table is ~9400 bytes, most of the back camera's slow start (camera_timing lines say how long)
 */
static uint32_t i2c_half_us = 2;        /* (12-03: 2 since owner's test -- both cameras normal, back opens in ~1.5 s) */
static uint64_t i2c_half_ticks;         /* the same in mach_absolute_time's ticks (hakios_cam8_init()) */
/*
 * boot-arg cam8_pause_max=N: each of a table's pauses at most N ms (0: as traced). Default 30 since 12-03: the wide's
 * 937 ms after 0x6bda (traced HyperOS idling, not a need of the sensor's) cut to 120 -- table clean, picture normal
 * (owner), first frame 4.3 s -> 2.5 s after the open
 */
static uint32_t pause_max = 30;

/*
 * (12-03) a spin on the clock, not delay_for_interval(): that one cost ~30 us a call here (the wide's table: 327 us a
 * byte, 3.1 s of I2C for 9400 bytes, where 9 bits of 10 us should be ~90 us)
 */
static void
half_bit(void)
{
	uint64_t end = mach_absolute_time() + i2c_half_ticks;

	while (mach_absolute_time() < end) {
	}
}

/* (2026-12-03) how long a camera's start takes, step by step: "cam8: timing: STEP +N ms" from sensor_run()'s start */
static uint64_t run_began;
static uint32_t cam_diag;               /* boot-arg cam8_diag=1: the C-PHY's 300 ms frame-count check and register dumps */

static uint64_t
run_ms(void)
{
	uint64_t ns = 0;

	absolutetime_to_nanoseconds(mach_absolute_time() - run_began, &ns);
	return ns / 1000000;
}

static void
line(unsigned n, bool high)
{
	wr(pin(n) + 4, 0);
	pin_cfg(n, CFG_PULL_UP | CFG_DRIVE(2) | (high ? 0 : CFG_OUTPUT));
}

static bool
level_of(unsigned n)
{
	return rd(pin(n) + 4) & 1;
}

static void
i2c_start(void)
{
	line(sda_pin, true);
	line(scl_pin, true);
	half_bit();
	line(sda_pin, false);
	half_bit();
	line(scl_pin, false);
	half_bit();
}

static void
i2c_stop(void)
{
	line(sda_pin, false);
	half_bit();
	line(scl_pin, true);
	half_bit();
	line(sda_pin, true);
	half_bit();
}

static bool
i2c_bit(bool out)
{
	bool in;

	line(sda_pin, out);
	half_bit();
	line(scl_pin, true);
	for (unsigned stretched = 0; !level_of(scl_pin) && stretched < 100; stretched++) {
		half_bit();
	}
	half_bit();
	in = level_of(sda_pin);
	line(scl_pin, false);
	return in;
}

static bool
i2c_write(uint8_t byte)
{
	for (int bit = 7; bit >= 0; bit--) {
		i2c_bit((byte >> bit) & 1);
	}
	return !i2c_bit(true);
}

static uint8_t
i2c_read(bool more)
{
	uint8_t byte = 0;

	for (int bit = 7; bit >= 0; bit--) {
		byte = (uint8_t)(byte << 1 | i2c_bit(true));
	}
	i2c_bit(!more);
	return byte;
}

/* a 16-bit register at a 16-bit address; false if nobody acknowledged (which byte is said) */
static bool
read16(uint8_t address, uint16_t reg, uint16_t *value)
{
	const char *failed = NULL;
	uint8_t hi, lo;

	i2c_start();
	if (!i2c_write((uint8_t)(address << 1))) {
		failed = "its address";
	} else if (!i2c_write((uint8_t)(reg >> 8)) || !i2c_write((uint8_t)reg)) {
		failed = "the register's address";
	}
	if (failed == NULL) {
		i2c_start();
		if (!i2c_write((uint8_t)(address << 1 | 1))) {
			failed = "its address (read)";
		}
	}
	if (failed != NULL) {
		i2c_stop();
		say("I2C 0x%02x: no acknowledgement of %s\n", address, failed);
		return false;
	}
	hi = i2c_read(true);
	lo = i2c_read(false);
	i2c_stop();
	*value = (uint16_t)(hi << 8 | lo);
	return true;
}

/* ---- RPMh (as hakios.pcie.c) ---- */

static uint32_t
rpmh_address(const char *name)
{
	const struct cmd_db_header *db = (const struct cmd_db_header *)cmd_db;
	char id[8] = { 0 };

	if (db->magic[0] != 0xdb || db->magic[1] != 0x30 || db->magic[2] != 0x03 || db->magic[3] != 0x0c) {
		return 0;
	}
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

/* a rail's levels from the command database's aux data (as hakios.gpu8.c's rpmh_resource) */
static uint32_t
rpmh_levels(const char *name, uint16_t *levels, unsigned *count)
{
	const struct cmd_db_header *db = (const struct cmd_db_header *)cmd_db;
	char id[8] = { 0 };

	*count = 0;
	strncpy(id, name, sizeof(id));
	for (unsigned s = 0; s < 8; s++) {
		const struct cmd_db_slave *slave = &db->slave[s];
		const struct cmd_db_entry *entry = (const struct cmd_db_entry *)(db->data + slave->header_offset);

		if (slave->id == 0 || slave->header_offset >= CMD_DB_SIZE - 0x1000 || slave->count > 512) {
			continue;
		}
		for (unsigned i = 0; i < slave->count; i++) {
			const uint8_t *aux;

			if (memcmp(entry[i].id, id, sizeof(id)) != 0) {
				continue;
			}
			aux = db->data + slave->data_offset + entry[i].offset;
			for (unsigned l = 0; l < entry[i].length / 2u && l < 16; l++) {
				levels[l] = (uint16_t)(aux[2 * l] | aux[2 * l + 1] << 8);
				if (l > 0 && levels[l] == 0) {
					break;
				}
				*count = l + 1;
			}
			return entry[i].address;
		}
	}
	return 0;
}

static bool rpmh_write(const uint32_t *address, const uint32_t *data, unsigned count);

/* a rail voted to the first of its levels at least `corner` (64 low SVS, 128 SVS, 256 nominal); never voted down here */
static bool
rail(const char *name, uint32_t corner)
{
	uint16_t levels[16];
	unsigned n, i;
	uint32_t a = rpmh_levels(name, levels, &n), index;

	if (a == 0 || n == 0) {
		say("rail %s: not in the command database\n", name);
		return false;
	}
	for (i = 0; i < n && levels[i] < corner; i++) {
	}
	index = i < n ? i : n - 1;
	if (!rpmh_write(&a, &index, 1)) {
		return false;
	}
	say("rail %s (%#x): level index %u = corner %u voted (of %u levels, the highest %u)\n", name, a, index, levels[index], n,
	    levels[n - 1]);
	return true;
}

/*
 * A bus clock manager voted (cam8=5 run 1, 22:18: the sensor's lines reached CSID-lite and the IFE-lite, whose write master
 * then overflowed with no SMMU fault: the camera's port qnm_camnoc_hf belongs to BCM "MM1" -- Linux interconnect
 * kaanapali.c -- which nobody votes; the display keeps only "MM0"). Vote as icc-bcm-voter: x / y = bandwidth (kB/s) x
 * the BCM's width / the node's (camnoc_hf 32 bytes) x 1000 / the BCM's unit (cmd-db aux: le32 unit, le16 width, u8 vcd);
 * command word commit 30 | valid 29 | x << 14 | y. MM0 is NOT voted from here: our slot's vote would replace the
 * display's own.
 */
/* an entry's address and its raw aux data (cmd-db) */
static uint32_t
rpmh_aux(const char *name, const uint8_t **aux, unsigned *len)
{
	const struct cmd_db_header *db = (const struct cmd_db_header *)cmd_db;
	char id[8] = { 0 };

	strncpy(id, name, sizeof(id));
	for (unsigned s = 0; s < 8; s++) {
		const struct cmd_db_slave *slave = &db->slave[s];
		const struct cmd_db_entry *entry = (const struct cmd_db_entry *)(db->data + slave->header_offset);

		if (slave->id == 0 || slave->header_offset >= CMD_DB_SIZE - 0x1000 || slave->count > 512) {
			continue;
		}
		for (unsigned i = 0; i < slave->count; i++) {
			if (memcmp(entry[i].id, id, sizeof(id)) == 0) {
				*aux = db->data + slave->data_offset + entry[i].offset;
				*len = entry[i].length;
				return entry[i].address;
			}
		}
	}
	return 0;
}

static bool
bcm_vote_node(const char *name, uint64_t ab_kbps, uint64_t ib_kbps, uint32_t node_bytes);

static bool
bcm_vote(const char *name, uint64_t ab_kbps, uint64_t ib_kbps)
{
	return bcm_vote_node(name, ab_kbps, ib_kbps, 32);       /* qnm_camnoc_hf: 32 bytes */
}

/* node_bytes = the node's buswidth x channels (icc-kaanapali.c: qns_mem_noc_hf 32 x 2, qns_llcc 16 x 4, ebi 4 x 4) */
static bool
bcm_vote_node(const char *name, uint64_t ab_kbps, uint64_t ib_kbps, uint32_t node_bytes)
{
	const uint8_t *aux = NULL;
	unsigned n = 0;
	uint32_t a = rpmh_aux(name, &aux, &n), unit, width, x, y, cmd;

	if (a == 0 || n < 6) {
		say("BCM %s: not in the command database (aux %u bytes)\n", name, n);
		return false;
	}
	unit = (uint32_t)aux[0] | (uint32_t)aux[1] << 8 | (uint32_t)aux[2] << 16 | (uint32_t)aux[3] << 24;
	width = (uint32_t)aux[4] | (uint32_t)aux[5] << 8;
	if (unit == 0) {
		say("BCM %s: unit 0 in its aux data\n", name);
		return false;
	}
	x = (uint32_t)(ab_kbps * (width ? width : node_bytes) / node_bytes * 1000 / unit);
	y = (uint32_t)(ib_kbps * (width ? width : node_bytes) / node_bytes * 1000 / unit);
	x = x > 0x3fff ? 0x3fff : (x ? x : 1);
	y = y > 0x3fff ? 0x3fff : (y ? y : 1);
	cmd = 1u << 30 | 1u << 29 | x << 14 | y;
	if (!rpmh_write(&a, &cmd, 1)) {
		return false;
	}
	say("BCM %s (%#x, unit %u width %u): x %u y %u voted (%#x)\n", name, a, unit, width, x, y, cmd);
	return true;
}

static bool
rpmh_write(const uint32_t *address, const uint32_t *data, unsigned count)
{
	uint32_t irq_enable;
	bool done = false;

	/* the sequencer's slot is shared with the DSPs' drivers (hakios.adsp.c, hakios.mpss.c): taken under their lock */
	lck_mtx_lock(&hakios_rsc_lock);
	irq_enable = rd(TCS(TCS_IRQ_ENABLE));
	for (int i = 0; rd(TCS(TCS_STATUS)) == 0; i++) {
		if (i > 2000) {
			lck_mtx_unlock(&hakios_rsc_lock);
			say("RPMh: the command slots stay busy\n");
			return false;
		}
		us(100);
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
			us(100);
		}
	}
	wr(TCS(TCS_CONTROL), rd(TCS(TCS_CONTROL)) & ~(TCS_CONTROL_TRIGGER | TCS_CONTROL_ENABLE));
	wr(TCS(TCS_CMD_ENABLE), 0);
	wr(TCS(TCS_WAIT_FOR_COMPLETION), 0);
	wr(TCS(TCS_IRQ_CLEAR), 1);
	wr(TCS(TCS_IRQ_ENABLE), irq_enable);
	lck_mtx_unlock(&hakios_rsc_lock);
	if (!done) {
		say("RPMh: no answer to the request\n");
	}
	return done;
}

/* a regulator on (voltage, high-power mode for an LDO, enable) or off */
static bool
supply(const struct supply *s, bool on)
{
	uint32_t a, addr[3], data[3];
	unsigned n = 0;

	if (s->gpio) {
		pin_out(s->gpio, on);
		say("%s (gpio%u) %s\n", s->what, s->gpio, on ? "on" : "off");
		return true;
	}
	if (!on && s->stay) {
		return true;
	}
	a = rpmh_address(s->name);
	if (a == 0) {
		say("%s (%s): not in the command database\n", s->what, s->name);
		return false;
	}
	if (on) {
		if (s->mv) {
			addr[n] = a + VRM_VOLTAGE;
			data[n++] = s->mv;
		}
		if (s->ldo) {
			addr[n] = a + VRM_MODE;
			data[n++] = VRM_MODE_LDO_HPM;
		}
	}
	addr[n] = a + VRM_ENABLE;
	data[n++] = on ? 1 : 0;
	if (!rpmh_write(addr, data, n)) {
		return false;
	}
	say("%s (%s at %#x) %s%s\n", s->what, s->name, a, on ? "on" : "off", on && s->mv ? "" : "");
	return true;
}

/* ---- clocks ---- */

/* a GCC branch: running already, or switched on and seen to run (bit 31 clears); else left as it was */
static bool
gcc_branch(uint32_t off, const char *name, bool turn_on)
{
	uint32_t before = rd(gcc + off);

	if ((before & 1) && !(before & (1u << 31))) {
		say("GCC %s (%#x): %#x, running\n", name, off, before);
		return true;
	}
	if (!turn_on) {
		say("GCC %s (%#x): %#x, NOT running\n", name, off, before);
		return false;
	}
	wr(gcc + off, before | 1);
	for (int i = 0; i < 100 && (rd(gcc + off) & (1u << 31)); i++) {
		us(10);
	}
	if (rd(gcc + off) & (1u << 31)) {
		wr(gcc + off, before);
		say("GCC %s (%#x): %#x, does not come on: left as it was\n", name, off, before);
		return false;
	}
	say("GCC %s (%#x): %#x -> %#x, running\n", name, off, before, rd(gcc + off));
	return true;
}

/*
 * The camera's top power domain (run 1, 11-12 20:58: without it every MCLK branch stayed off, 0x88000001, as dada's on the
 * SM8750). Linux's camcc-kaanapali.c: camcc at 0x956d000 (dt), on the MMCX and MXC rails (use_rpm); always-on branches
 * 0x21398 drv_ahb, 0x21390 drv_xo, 0x21364 gdsc_clk, 0x21368 sleep_clk; cam_cc_titan_top_gdsc GDSCR 0x21334 (power
 * domain 5, the sensors' dt power-domains), POLL_CFG_GDSCR | RETAIN_FF_ENABLE, en_rest / en_few wait 2, clk_dis wait 15.
 * Left on afterwards (and the rails never voted down: the display may hang on MMCX).
 */
#define CAMCC_PHYS              0x0956d000UL
#define CAMCC_SIZE              0x30000UL
#define TITAN_TOP_GDSCR         0x21334
#define TITAN_TOP_CFG_GDSCR     (TITAN_TOP_GDSCR + 4)

static vm_offset_t camcc;

static bool
camcc_branch(uint32_t off, const char *name)
{
	uint32_t before = rd(camcc + off);

	if ((before & 1) && !(before & (1u << 31))) {
		say("camcc %s (%#x): %#x, running\n", name, off, before);
		return true;
	}
	wr(camcc + off, before | 1);
	for (int i = 0; i < 100 && (rd(camcc + off) & (1u << 31)); i++) {
		us(10);
	}
	say("camcc %s (%#x): %#x -> %#x (%s)\n", name, off, before, rd(camcc + off),
	    (rd(camcc + off) & (1u << 31)) ? "STILL OFF" : "running");
	return !(rd(camcc + off) & (1u << 31));
}

static bool
titan_top(void)
{
	uint32_t corner = level >= 5 ? 256 : 128, before, v;   /* level 5: 400 MHz PHY / CSID clocks = Android's "level 4", nominal */

	(void)PE_parse_boot_argn("cam8_mm", &corner, sizeof(corner));
	if (!rail("mmcx.lvl", corner) || !rail("mxc.lvl", corner)) {
		say("the camera's rails not voted: its clock controller is not touched\n");
		return false;
	}
	ms(1);
	camcc = ml_io_map(CAMCC_PHYS, CAMCC_SIZE);
	(void)camcc_branch(0x21398, "drv_ahb");
	(void)camcc_branch(0x21390, "drv_xo");
	(void)camcc_branch(0x21364, "gdsc_clk");
	(void)camcc_branch(0x21368, "sleep_clk");
	before = rd(camcc + TITAN_TOP_GDSCR);
	if (rd(camcc + TITAN_TOP_CFG_GDSCR) & (1u << 16)) {
		say("titan_top_gdsc: %#x, cfg %#x: ON already\n", before, rd(camcc + TITAN_TOP_CFG_GDSCR));
		return true;
	}
	v = (before & ~(0xfffu << 12)) | 2u << 20 | 2u << 16 | 0xfu << 12 | 1u << 11;  /* waits, RETAIN_FF_ENABLE */
	wr(camcc + TITAN_TOP_GDSCR, v);
	wr(camcc + TITAN_TOP_GDSCR, v & ~1u);                                           /* SW_COLLAPSE off: power on */
	for (int i = 0; i < 500 && !(rd(camcc + TITAN_TOP_CFG_GDSCR) & (1u << 16)); i++) {
		us(10);
	}
	say("titan_top_gdsc: %#x -> %#x, cfg %#x (%s)\n", before, rd(camcc + TITAN_TOP_GDSCR), rd(camcc + TITAN_TOP_CFG_GDSCR),
	    (rd(camcc + TITAN_TOP_CFG_GDSCR) & (1u << 16)) ? "ON" : "NOT ON");
	return (rd(camcc + TITAN_TOP_CFG_GDSCR) & (1u << 16)) != 0;
}

#define MCLK_CMD(n)             (0x4000u + 0x1cu * (n))
#define MCLK_CFG(n)             (MCLK_CMD(n) + 4)
#define MCLK_CBCR(n)            (MCLK_CMD(n) + 0x18)

static void
mclkcc_dump(void)
{
	char text[180];
	int n = 0;

	for (uint32_t off = 0x4000; off < 0x4120; off += 4) {
		uint32_t v = rd(mclkcc + off);

		if (v != 0) {
			n += snprintf(text + n, sizeof(text) - (size_t)n, " %x=%x", off, v);
		}
		if (n > (int)sizeof(text) - 24 || off + 4 == 0x4120) {
			say("MCLK controller:%s\n", n ? text : " (all zero)");
			n = 0;
		}
	}
}

/* MCLK n at 19.2 MHz straight from the crystal; true if its branch runs */
static bool
mclk(unsigned n, unsigned pin_n, bool on)
{
	uint32_t cbcr;

	if (!mclkcc_usable) {
		return false;
	}
	if (!on) {
		wr(mclkcc + MCLK_CBCR(n), rd(mclkcc + MCLK_CBCR(n)) & ~1u);
		wr(mclkcc + MCLK_CMD(n), rd(mclkcc + MCLK_CMD(n)) & ~2u);
		pin_out(pin_n, false);
		return true;
	}
	cbcr = rd(mclkcc + MCLK_CBCR(n));
	if (!(cbcr & (1u << 31)) && !(cbcr & 1)) {
		say("MCLK%u: its branch at %#x reads %#x -- not a stopped branch: the layout is not as assumed, MCLK left alone\n",
		    n, MCLK_CBCR(n), cbcr);
		return false;
	}
	wr(mclkcc + MCLK_CMD(n), rd(mclkcc + MCLK_CMD(n)) | 2);          /* the root forced on */
	wr(mclkcc + MCLK_CFG(n), (rd(mclkcc + MCLK_CFG(n)) & ~0x371fu) | 1u); /* the crystal (source 0), divided by 1 */
	wr(mclkcc + MCLK_CMD(n), rd(mclkcc + MCLK_CMD(n)) | 1);          /* update */
	for (int i = 0; i < 100 && (rd(mclkcc + MCLK_CMD(n)) & 1); i++) {
		us(10);
	}
	wr(mclkcc + MCLK_CBCR(n), rd(mclkcc + MCLK_CBCR(n)) | 1);
	for (int i = 0; i < 100 && (rd(mclkcc + MCLK_CBCR(n)) & (1u << 31)); i++) {
		us(10);
	}
	pin_cfg(pin_n, CFG_FUNC(1) | CFG_DRIVE(2));
	{
		unsigned ones = 0;

		for (unsigned i = 0; i < 1000; i++) {
			ones += rd(pin(pin_n) + 4) & 1;
		}
		say("MCLK%u: cmd %#x cfg %#x branch %#x (%s); gpio%u %#x: %u of 1000 samples high (%s)\n", n,
		    rd(mclkcc + MCLK_CMD(n)), rd(mclkcc + MCLK_CFG(n)), rd(mclkcc + MCLK_CBCR(n)),
		    (rd(mclkcc + MCLK_CBCR(n)) & (1u << 31)) ? "STILL OFF" : "running", pin_n, rd(pin(pin_n)), ones,
		    ones > 0 && ones < 1000 ? "it toggles" : "still");
	}
	return !(rd(mclkcc + MCLK_CBCR(n)) & (1u << 31));
}

/* ---- a sensor ---- */

static void
show_pins(const struct sensor *s)
{
	say("%s: pins sda gpio%u %#x/%#x, scl gpio%u %#x/%#x, reset gpio%u %#x/%#x, mclk gpio%u %#x\n", s->name,
	    s->sda, rd(pin(s->sda)), rd(pin(s->sda) + 4), s->scl, rd(pin(s->scl)), rd(pin(s->scl) + 4), s->reset,
	    rd(pin(s->reset)), rd(pin(s->reset) + 4), s->mclk_pin, rd(pin(s->mclk_pin)));
}

static void
power_down(const struct sensor *s, int supplies_on)
{
	(void)mclk(s->mclk, s->mclk_pin, false);
	ms(1);
	pin_out(s->reset, false);
	ms(1);
	for (int i = supplies_on - 1; i >= 0; i--) {
		(void)supply(&s->up[i], false);
		ms(1);
	}
	/* the bus's pins back to plain inputs with their pull-ups (as found after the boot loader: function 0) */
	pin_cfg(s->sda, CFG_PULL_UP);
	pin_cfg(s->scl, CFG_PULL_UP);
	say("%s: powered down\n", s->name);
}

static void
run_sensor(const struct sensor *s, bool keep)
{
	static const struct supply bob2 = { "BOB2", "B2B_E0", 3296, false, 2 };
	int on = 0;
	uint16_t id = 0;
	bool mclk_ok;

	say("---- %s ----\n", s->name);
	show_pins(s);
	pin_out(s->reset, false);
	ms(1);
	if (!supply(&bob2, true)) {
		say("%s: BOB2 not voted: nothing more\n", s->name);
		return;
	}
	ms(bob2.after_ms);
	for (; s->up[on].name != NULL; on++) {
		if (!supply(&s->up[on], true)) {
			say("%s: a supply was not voted: powered down again\n", s->name);
			power_down(s, on);
			return;
		}
		ms(s->up[on].after_ms);
	}
	mclk_ok = mclk(s->mclk, s->mclk_pin, true);
	ms(1);
	pin_out(s->reset, true);
	ms(10);
	sda_pin = s->sda;
	scl_pin = s->scl;
	line(sda_pin, true);
	line(scl_pin, true);
	half_bit();
	say("%s: the bus at rest: sda %u scl %u (MCLK %s)\n", s->name, level_of(sda_pin), level_of(scl_pin),
	    mclk_ok ? "running" : "NOT running");
	if (read16(s->address, CHIP_ID_REG, &id)) {
		say("%s: CHIP ID 0x%04x at 0x%04x -- %s\n", s->name, id, CHIP_ID_REG,
		    id == CHIP_ID ? "an OV50M, AS EXPECTED: THE SENSOR ANSWERS" : "not the expected 0x504d");
		/* the same read once more, and the bytes around it */
		for (uint16_t r = 0x300a; r <= 0x300c; r++) {
			uint16_t v;

			if (read16(s->address, r, &v)) {
				say("%s:   register 0x%04x: 0x%04x\n", s->name, r, v);
			}
		}
	}
	if (keep) {
		say("%s: left powered (cam8_keep)\n", s->name);
		return;
	}
	power_down(s, on);
}

/* ---- stages 3 / 4: the IFE-lite path (test pattern -> CSID-lite 0 -> IFE-lite 0 -> memory) ---- */
/*
 * Numbers: Qualcomm's camera-kernel (CodeLinaro camera-kernel.lnx.9.0.r2-rel with CONFIG_ARCH_CANOE, kept in
 * ~/port/ref/camera-kernel-9.0): csid-lite1080 = cam_ife_csid_lite_common_reg_v1.h (+ cam_ife_csid_hw_ver2.c's sequences),
 * vfe-lite1080 = cam_vfe_lite108x.h (top at +0x9000, bus at +0x9800, client 0 = RDI 0 at bus + 0x500; bus ver3), tpg 1.4 =
 * tpg_hw_v_1_4_0.h / tpg_hw_v_1_4.c; Linux's camcc-kaanapali.c (~/port/ref/linux-camcc: PLL0 1200 MHz, RCGs, branches;
 * PLL type taycan eko_t = taycan elu registers, lucid_evo sequence, as hakios.gpu8.c's pll0_on). Popsicle's dt: csid-lite0
 * and ife-lite0 share 0x92d3000 (power domain titan_top only); tpg13 at 0x93fd000 = the CSID's TPG number 1; the IFEs'
 * stream 0x1c00 mask 0 on the apps SMMU (hypervisor-emulated: unmatched streams fault, no bypass -> touch's bank shared,
 * as the speakers do); cam_smmu "expanded_memory": the bus takes addresses >> 8 (+ the low byte in addr_cfg).
 *
 *   cam8=3  clocks of the path (GCC camera AXIs, camcc PLL0, RCGs, branches) and each block's version register, read only
 *           once its clocks are seen running
 *   cam8=4  ... and one test pattern run: TPG 1 (4 frames of 640 x 480 RAW10 colour bars, D-PHY 4 lanes) -> CSID-lite 0
 *           RDI 0 (payload only) -> IFE-lite 0 RDI 0 write master (PLAIN128, line based) -> 1 MB at IOVA 0x3c000000;
 *           then the counters, interrupt statuses, the SMMU bank's fault status and the buffer read back; all stopped
 */
#define CSID_LITE_PHYS          0x092d3000UL
#define CSID_LITE_SIZE          0x12000UL       /* the IFE-lite lies inside: top 0x9000, bus 0x9800 */
#define IFE_TOP                 0x9000u
#define IFE_BUS                 0x9800u
#define IFE_WM0                 (IFE_BUS + 0x500u)
#define TPG_PHYS                0x093fd000UL
#define CPAS_PHYS               0x0900b000UL
#define CAM_SMMU_PHYS           0x15000000UL
#define CAM_STREAM              0x1c00u
#define CAM_IOVA                0x3c000000ULL   /* 2 MB slot 0x1e0 of touch's bank (touch 0x100000, speakers 0x10000000, radio 0x20000000 on) */
#define CAM_BYTES               (1u << 20)
#define CAM_FILL                0x5au

#define GCC_CAMERA_HF_AXI       0x26014
#define GCC_CAMERA_SF_AXI       0x26028

#define TP_W                    640u
#define TP_H                    480u
#define TP_LINE                 (TP_W * 5u / 4u)        /* RAW10 as it comes off the wire: 800 bytes a line */
#define TP_FRAME                (TP_LINE * TP_H)
#define TP_DT                   0x2bu                   /* RAW10 */
#define TP_FRAMES               4u

/* CSID-lite (cam_ife_csid_lite_common_reg_v1.h) */
#define CSID_HW_VERSION         0x000
#define CSID_RESET_CFG          0x108
#define CSID_RESET_CMD          0x10c
#define CSID_IRQ_CMD            0x110
#define CSID_RUP_CMD            0x114
#define CSID_AUP_CMD            0x118
#define CSID_RUP_AUP_CMD        0x11c
#define CSID_TOP_IRQ_STATUS     0x180
#define CSID_TOP_IRQ_MASK       0x184
#define CSID_TOP_IRQ_CLEAR      0x188
#define CSID_RX_IRQ_STATUS      0x1b0
#define CSID_RX_IRQ_MASK        0x1b4
#define CSID_RX_IRQ_CLEAR       0x1b8
#define CSID_RDI0_IRQ_STATUS    0x224
#define CSID_RDI0_IRQ_MASK      0x228
#define CSID_RDI0_IRQ_CLEAR     0x22c
#define CSID_RX_CFG0            0x880
#define CSID_RX_CFG1            0x884
#define CSID_RX_TOTAL_PKTS      0x8c0
#define CSID_RX_TOTAL_CRC_ERR   0x8c8
#define CSID_RX_LONG_PKT_0      0x8a0
#define CSID_RX_CAPTURE_CTRL    0x888
#define CSID_RX_UNMAP_HDR_0     0x890
#define CSID_RX_CPHY_HDR        0x8ac
#define CSID_RX_SHORT_PKT_0     0x898
#define CSID_RX_SHORT_PKT_1     0x89c
#define CSID_RX_LANE0_MISR      0x8b0
#define CSID_RDI0               0x3000u
#define CSID_PATH_CFG0          0x080
#define CSID_PATH_CTRL          0x088
#define CSID_PATH_DEBUG_CAMIF0  0x0c8
#define CSID_PATH_HALT_STATUS   0x0f8
#define CSID_PATH_FMT_MEASURE0  0x118

/* TPG 1.4 (tpg_hw_v_1_4_0.h): VC 0, data type slot 0 */
#define TPG_HW_VERSION          0x000
#define TPG_HW_STATUS           0x004
#define TPG_CTRL                0x064
#define TPG_VC0_CFG0            0x068
#define TPG_VC0_LFSR_SEED       0x06c
#define TPG_VC0_HBI             0x070
#define TPG_VC0_VBI             0x074
#define TPG_VC0_COLOR_BARS      0x078
#define TPG_VC0_DT0_CFG0        0x07c
#define TPG_VC0_DT0_CFG1        0x080
#define TPG_VC0_DT0_CFG2        0x084
#define TPG_VC0_THROTTLE        0x0ac
#define TPG_TOP_IRQ_STATUS      0x1e0
#define TPG_TOP_IRQ_MASK        0x1e4
#define TPG_TOP_IRQ_CLEAR       0x1e8
#define TPG_IRQ_CMD             0x1f0
#define TPG_CTRL_CMD            0x1f4

/* IFE-lite (cam_vfe_lite108x.h): top registers from the top's base, bus registers from the bus's, client from its own */
#define IFE_TOP_IRQ_STATUS0     0x154
#define IFE_TOP_IRQ_MASK0       0x164
#define IFE_TOP_IRQ_CLEAR0      0x174
#define IFE_TOP_IRQ_CMD         0x188
#define IFE_TOP_DIAG_FRM_CNT    0x268
#define IFE_BUS_IRQ_MASK0       0x018
#define IFE_BUS_IRQ_CLEAR0      0x020
#define IFE_BUS_IRQ_STATUS0     0x028
#define IFE_BUS_IRQ_CMD         0x030
#define IFE_BUS_VIOLATION       0x064
#define IFE_BUS_OVERFLOW        0x068
#define IFE_BUS_SIZE_VIOLATION  0x070
#define WM_CFG                  0x000
#define WM_IMAGE_ADDR           0x004
#define WM_FRAME_INCR           0x008
#define WM_IMAGE_CFG0           0x00c
#define WM_IMAGE_CFG1           0x010
#define WM_IMAGE_CFG2           0x014
#define WM_PACKER_CFG           0x018
#define WM_IRQ_SUBSAMPLE_PERIOD 0x030
#define WM_IRQ_SUBSAMPLE_PATTERN 0x034
#define WM_MMU_PREFETCH_CFG     0x060
#define WM_MMU_PREFETCH_MAX     0x064
#define WM_ADDR_CFG             0x070
#define WM_DEBUG_STATUS_0       0x080
#define WM_ADDR_STATUS_0        0x090

/* camcc (camcc-kaanapali.c): PLL0, the RCGs (+0 command, +4 [4:0] 2 x divider - 1, [10:8] source), the branches */
#define PLL_MODE                0x00
#define PLL_OPMODE              0x04
#define PLL_L                   0x10
#define PLL_ALPHA               0x14
#define PLL_USER_CTL            0x18
#define PLL_USER_CTL_U          0x1c
#define PLL_CONFIG_CTL          0x20
#define PLL_CONFIG_CTL_U        0x24
#define PLL_CONFIG_CTL_U1       0x28
#define PLL_TEST_CTL            0x2c
#define PLL_TEST_CTL_U          0x30
#define PLL_OUTCTRL             (1u << 0)
#define PLL_RESET_N             (1u << 2)
#define PLL_LOCK_DET            (1u << 31)
#define SRC_PLL0_MAIN           1u
#define SRC_PLL0_EVEN           2u

struct rcg {
	const char *name;
	uint32_t off, source, half_div;         /* half_div: 2 x the divider */
	uint32_t mhz;
};

/* PLL0 = 1200 MHz, its even output 600 */
static const struct rcg path_rcgs[] = {
	{ "slow_ahb", 0x20100, SRC_PLL0_EVEN, 15, 80 },
	{ "fast_ahb", 0x200dc, SRC_PLL0_EVEN, 4, 300 },
	{ "camnoc_rt_axi", 0x212cc, SRC_PLL0_EVEN, 4, 300 },
	/*
	 * 480 MHz (dt "nominal", PLL0 / 2.5; 11-13): the CSIPHY driver wants cphy_rx > data rate / 16 for C-PHY (tele 6.404
	 * G -> 400.25 MHz, wide 7.88 G -> 492), / 8 for D-PHY (front 312, ultra 293). At 400 the tele streamed (its frame
	 * count ran) but its trios read status 0xc and no packet reached the CSID.
	 */
	{ "cphy_rx", 0x21064, SRC_PLL0_MAIN, 5, 480 },
	{ "ife_lite", 0x21144, SRC_PLL0_MAIN, 6, 400 },
	{ "ife_lite_csid", 0x21170, SRC_PLL0_MAIN, 6, 400 },
};

struct branch {
	const char *name;
	uint32_t off;
};

static const struct branch path_branches[] = {
	{ "cam_top_ahb", 0x2137c }, { "cam_top_fast_ahb", 0x2136c }, { "core_ahb", 0x21348 }, { "camnoc_rt_axi", 0x212e4 },
	{ "ife_lite_ahb", 0x2119c }, { "ife_lite", 0x2115c }, { "ife_lite_csid", 0x21188 }, { "ife_lite_cphy_rx", 0x21198 },
	{ "camnoc_rt_ife_lite", 0x2116c }, { "csid_csiphy_rx", 0x20020 },
};

static vm_offset_t lite, tpg, cpas;

static bool
camcc_pll0(void)
{
	vm_offset_t p = camcc;

	if ((rd(p + PLL_OPMODE) & 1) && (rd(p + PLL_MODE) & PLL_OUTCTRL) && (rd(p + PLL_MODE) & PLL_LOCK_DET)) {
		say("camcc PLL0 runs already: mode %#x L %#x user %#x\n", rd(p + PLL_MODE), rd(p + PLL_L), rd(p + PLL_USER_CTL));
		return true;
	}
	say("camcc PLL0 before: mode %#x opmode %#x L %#x alpha %#x user %#x\n", rd(p + PLL_MODE), rd(p + PLL_OPMODE),
	    rd(p + PLL_L), rd(p + PLL_ALPHA), rd(p + PLL_USER_CTL));
	wr(p + PLL_L, 0x3e | 0x48u << 16);      /* L 0x3e, cal_l 0x48 */
	wr(p + PLL_ALPHA, 0x8000);
	wr(p + PLL_CONFIG_CTL, 0x25c400e7);
	wr(p + PLL_CONFIG_CTL_U, 0x0a8062e0);
	wr(p + PLL_CONFIG_CTL_U1, 0xf51dea20);
	wr(p + PLL_USER_CTL, 0x00008408);
	wr(p + PLL_USER_CTL_U, 0x00000002);
	wr(p + PLL_TEST_CTL, 0);
	wr(p + PLL_TEST_CTL_U, 0);
	wr(p + PLL_MODE, rd(p + PLL_MODE) & ~PLL_OUTCTRL);
	wr(p + PLL_OPMODE, 0);                  /* standby */
	wr(p + PLL_MODE, rd(p + PLL_MODE) | PLL_RESET_N);
	wr(p + PLL_OPMODE, 1);                  /* run */
	for (int i = 0; i < 100 && !(rd(p + PLL_MODE) & PLL_LOCK_DET); i++) {
		us(10);
	}
	if (!(rd(p + PLL_MODE) & PLL_LOCK_DET)) {
		say("camcc PLL0 does NOT lock: mode %#x\n", rd(p + PLL_MODE));
		return false;
	}
	wr(p + PLL_USER_CTL, rd(p + PLL_USER_CTL) | 7);         /* main, even, odd outputs */
	wr(p + PLL_MODE, rd(p + PLL_MODE) | PLL_OUTCTRL);
	say("camcc PLL0 locked (1200 MHz): mode %#x L %#x user %#x\n", rd(p + PLL_MODE), rd(p + PLL_L), rd(p + PLL_USER_CTL));
	return true;
}

/* an RCG set (its root forced on, as cam8's MCLKs: an update of a root nobody requests may never finish) */
static bool
camcc_rcg(const struct rcg *r)
{
	vm_offset_t cmd = camcc + r->off, cfg = cmd + 4;
	uint32_t before_cmd = rd(cmd), before_cfg = rd(cfg);

	wr(cmd, rd(cmd) | 2);
	/*
	 * bit 20 = HW_CLK_CTRL (the root handed to hardware voting -- CESTA on SM8850): found set on every camcc RCG; Linux's
	 * clk_rcg2 configure clears it unless the RCG is marked hw_clk_ctrl (none in camcc-kaanapali.c). Cleared here too
	 * (cam8=5 runs 1-4 kept it: the IFE-lite write master overflowed, nothing reached the NoC).
	 */
	wr(cfg, (rd(cfg) & ~(0x71fu | 1u << 20)) | r->source << 8 | (r->half_div - 1));
	wr(cmd, rd(cmd) | 1);
	for (int i = 0; i < 100 && (rd(cmd) & 1); i++) {
		us(10);
	}
	say("camcc RCG %s (%#x) %u MHz: cmd %#x cfg %#x -> cmd %#x cfg %#x (%s)\n", r->name, r->off, r->mhz, before_cmd, before_cfg,
	    rd(cmd), rd(cfg), (rd(cmd) & 1) ? "UPDATE PENDING" : (rd(cmd) & (1u << 31)) ? "ROOT OFF" : "running");
	return !(rd(cmd) & 1) && !(rd(cmd) & (1u << 31));
}

static bool
path_clocks(void)
{
	bool ok = true;

	ok &= gcc_branch(GCC_CAMERA_HF_AXI, "camera_hf_axi", true);
	ok &= gcc_branch(GCC_CAMERA_SF_AXI, "camera_sf_axi", true);
	if (!camcc_pll0()) {
		return false;
	}
	for (unsigned i = 0; i < sizeof(path_rcgs) / sizeof(path_rcgs[0]); i++) {
		ok &= camcc_rcg(&path_rcgs[i]);
	}
	for (unsigned i = 0; i < sizeof(path_branches) / sizeof(path_branches[0]); i++) {
		ok &= camcc_branch(path_branches[i].off, path_branches[i].name);
	}
	return ok;
}

static void
path_versions(void)
{
	cpas = ml_io_map(CPAS_PHYS, 0x1000);
	lite = ml_io_map(CSID_LITE_PHYS, CSID_LITE_SIZE);
	tpg = ml_io_map(TPG_PHYS, 0x1000);
	say("versions: CPAS titan %#x cpas %#x; CSID-lite 0 %#x\n", rd(cpas + 0), rd(cpas + 4), rd(lite + CSID_HW_VERSION));
	say("versions: IFE-lite 0 top %#x bus %#x; TPG 1 %#x status %#x\n", rd(lite + IFE_TOP + 0), rd(lite + IFE_BUS + 0),
	    rd(tpg + TPG_HW_VERSION), rd(tpg + TPG_HW_STATUS));
}

/* ---- the frame's memory behind the SMMU ---- */

static vm_offset_t cam_buf, cam_l3, cam_smmu, cam_cb;
static uint32_t cam_group = ~0u, cam_bank;

static uint32_t
cam_smmu_group(uint32_t groups)
{
	for (uint32_t n = 0; n < groups; n++) {
		uint32_t smr = rd(cam_smmu + 0x800 + 4 * n);

		if ((smr >> 31) && (smr & 0xffff) == CAM_STREAM) {
			return n;
		}
	}
	/* the highest free group (S2CR "fault"), as hakios.pcie.c / hakios.adsp.c pick theirs */
	for (uint32_t n = groups; n-- > 6;) {
		if (rd(cam_smmu + 0x800 + 4 * n) == 0 && (rd(cam_smmu + 0xc00 + 4 * n) >> 16 & 3) == 2) {
			return n;
		}
	}
	return groups;
}

static uint32_t cam_bytes = CAM_BYTES, cam_slots;      /* the buffer; 2 MB slots of touch's level-2 table it takes */

static bool
cam_memory_on(uint32_t bytes)
{
	uint64_t *l3;
	uint32_t groups, syna = 0;
	bool shared = false;

	/* (12377: touch is touchscreen=1 here, not 16.5's syna=N; sm8850_dsp.c's speakers ask the same) */
	if (!(PE_parse_boot_argn("syna", &syna, sizeof(syna)) && syna != 0) &&
	    !(PE_parse_boot_argn("touchscreen", &syna, sizeof(syna)) && syna != 0)) {
		say("memory: no touch driver (syna= / touchscreen=) -> no SMMU bank to share: no run\n");
		return false;
	}
	cam_bytes = bytes;
	cam_slots = (bytes + (2u << 20) - 1) / (2u << 20);
	if (kmem_alloc(kernel_map, &cam_buf, cam_bytes, KMA_KOBJECT | KMA_DATA, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS ||
	    kmem_alloc(kernel_map, &cam_l3, 4096u * cam_slots, KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) !=
	    KERN_SUCCESS) {
		say("memory: no %u KB\n", cam_bytes >> 10);
		return false;
	}
	memset((void *)cam_buf, CAM_FILL, cam_bytes);
	l3 = (uint64_t *)cam_l3;
	for (uint32_t off = 0; off < cam_bytes; off += 0x1000) {
		/* page, attribute 0, read/write, inner shareable, access flag (as the speakers' entries); one table per 2 MB */
		l3[off >> 12] = kvtophys(cam_buf + off) | 3 | 1u << 6 | 3u << 8 | 1u << 10;
	}
	flush_dcache64((addr64_t)cam_buf, cam_bytes, FALSE);
	flush_dcache64((addr64_t)cam_l3, 4096u * cam_slots, FALSE);
	cam_smmu = ml_io_map(CAM_SMMU_PHYS, 0x2000);
	groups = rd(cam_smmu + 0x20) & 0xff;
	cam_group = cam_smmu_group(groups);
	if (cam_group == groups) {
		say("memory: the SMMU has no free match group\n");
		cam_group = ~0u;
		return false;
	}
	for (unsigned tries = 0; tries < 300 && !(shared = hakios_touch_smmu_share(CAM_IOVA, kvtophys(cam_l3), &cam_bank)); tries++) {
		ms(100);
	}
	if (!shared) {
		say("memory: touch's SMMU bank not set up after 30 s: no run\n");
		cam_group = ~0u;
		return false;
	}
	for (uint32_t s = 1; s < cam_slots; s++) {
		if (!hakios_touch_smmu_share(CAM_IOVA + ((uint64_t)s << 21), kvtophys(cam_l3 + 4096u * s), &cam_bank)) {
			say("memory: slot %u not given: no run\n", s);
			while (s-- > 0) {
				(void)hakios_touch_smmu_share(CAM_IOVA + ((uint64_t)s << 21), 0, &cam_bank);
			}
			cam_group = ~0u;
			return false;
		}
	}
	cam_cb = ml_io_map(CAM_SMMU_PHYS + (128 + cam_bank) * 0x1000UL, 0x1000);
	wr(cam_cb + 0x58, rd(cam_cb + 0x58));   /* old faults cleared (FSR is write-1-to-clear) */
	/*
	 * cam8=5 runs 1 / 2 (22:18 / 22:25): the write master overflowed with backpressure and no fault in the bank -> its
	 * streams may not be exactly 0x1c00 (cam_hf_qtb covers 0x1c00 + 0x400): unmatched streams fault globally on this
	 * hypervisor-emulated SMMU. Run 3 (22:31) with mask 0x3ff: KERNEL DATA ABORT at this SMR write -- the hypervisor
	 * refuses a masked group. So exactly 0x1c00 (mask 0) again; the global fault registers (sGFSYNR1 = the stream id of
	 * an unmatched transaction) are logged by path_status to find the real one.
	 */
	{
		uint32_t smask = 0;

		(void)PE_parse_boot_argn("cam8_smask", &smask, sizeof(smask));
		say("SMMU before: sGFSR %#x sGFSYNR0 %#x sGFSYNR1 %#x sGFAR %#x%08x\n", rd(cam_smmu + 0x48), rd(cam_smmu + 0x50),
		    rd(cam_smmu + 0x54), rd(cam_smmu + 0x44), rd(cam_smmu + 0x40));
		wr(cam_smmu + 0xc00 + 4 * cam_group, cam_bank);
		wr(cam_smmu + 0x800 + 4 * cam_group, 1u << 31 | (smask & 0x7fff) << 16 | CAM_STREAM);
	}
	say("memory: %u KB (%u slots) at IOVA %#llx (first page %#llx); stream %#x in group %u (SMR %#x S2CR %#x) -> bank %u\n",
	    cam_bytes >> 10, cam_slots, CAM_IOVA, kvtophys(cam_buf), CAM_STREAM, cam_group, rd(cam_smmu + 0x800 + 4 * cam_group),
	    rd(cam_smmu + 0xc00 + 4 * cam_group), cam_bank);
	return true;
}

static void
cam_memory_off(void)
{
	uint32_t bank;

	if (cam_group != ~0u) {
		wr(cam_smmu + 0x800 + 4 * cam_group, 0);
		wr(cam_smmu + 0xc00 + 4 * cam_group, 2u << 16);         /* back to "fault", as found */
		cam_group = ~0u;
		for (uint32_t s = 0; s < cam_slots; s++) {
			(void)hakios_touch_smmu_share(CAM_IOVA + ((uint64_t)s << 21), 0, &bank);
		}
		say("memory: stream %#x let go, %u slots given back\n", CAM_STREAM, cam_slots);
	}
	/* the pages are kept: a write still in flight must not land in someone else's memory */
}

/* ---- the test pattern run ---- */

static void
path_status(const char *when)
{
	vm_offset_t rdi = lite + CSID_RDI0, wm = lite + IFE_WM0;

	say("%s: TPG status %#x irq %#x | CSID top %#x rx %#x rdi0 %#x\n", when, rd(tpg + TPG_HW_STATUS),
	    rd(tpg + TPG_TOP_IRQ_STATUS), rd(lite + CSID_TOP_IRQ_STATUS), rd(lite + CSID_RX_IRQ_STATUS),
	    rd(lite + CSID_RDI0_IRQ_STATUS));
	say("%s: CSID rx packets %u crc errors %u last long pkt %#x | rdi0 camif0 %#x halt %#x measure %#x\n", when,
	    rd(lite + CSID_RX_TOTAL_PKTS), rd(lite + CSID_RX_TOTAL_CRC_ERR), rd(lite + CSID_RX_LONG_PKT_0),
	    rd(rdi + CSID_PATH_DEBUG_CAMIF0), rd(rdi + CSID_PATH_HALT_STATUS), rd(rdi + CSID_PATH_FMT_MEASURE0));
	{
		/* rx irq bit 28 UNMAPPED_VC_DT: header of a long packet no path takes (VC >> 22, DT >> 16 & 0x3f, WC & 0xffff) */
		uint32_t un = rd(lite + CSID_RX_UNMAP_HDR_0), cp = rd(lite + CSID_RX_CPHY_HDR);

		say("%s: CSID unmapped long pkt %#x (VC %u DT %#x WC %u) hdr1 %#x | cphy hdr %#x (VC %u DT %#x WC %u)\n", when,
		    un, un >> 22 & 0x1f, un >> 16 & 0x3f, un & 0xffff, rd(lite + CSID_RX_UNMAP_HDR_0 + 4), cp, cp >> 22 & 0x1f,
		    cp >> 16 & 0x3f, cp & 0xffff);
	}
	say("%s: CSID short pkt %#x %#x | lane MISR %#x %#x %#x %#x | TPG ctrl %#x cmd %#x\n", when, rd(lite + CSID_RX_SHORT_PKT_0),
	    rd(lite + CSID_RX_SHORT_PKT_1), rd(lite + CSID_RX_LANE0_MISR), rd(lite + CSID_RX_LANE0_MISR + 4),
	    rd(lite + CSID_RX_LANE0_MISR + 8), rd(lite + CSID_RX_LANE0_MISR + 12), rd(tpg + TPG_CTRL), rd(tpg + TPG_CTRL_CMD));
	say("%s: IFE top irq %#x frames %#x | bus irq %#x viol %#x ovf %#x size %#x\n", when,
	    rd(lite + IFE_TOP + IFE_TOP_IRQ_STATUS0), rd(lite + IFE_TOP + IFE_TOP_DIAG_FRM_CNT),
	    rd(lite + IFE_BUS + IFE_BUS_IRQ_STATUS0), rd(lite + IFE_BUS + IFE_BUS_VIOLATION), rd(lite + IFE_BUS + IFE_BUS_OVERFLOW),
	    rd(lite + IFE_BUS + IFE_BUS_SIZE_VIOLATION));
	say("%s: WM0 cfg %#x debug %#x addr status %#x %#x\n", when, rd(wm + WM_CFG), rd(wm + WM_DEBUG_STATUS_0),
	    rd(wm + WM_ADDR_STATUS_0), rd(wm + WM_ADDR_STATUS_0 + 4));
	if (cam_cb) {
		say("%s: SMMU bank %u: FSR %#x FAR %#x%08x FSYNR0 %#x | global sGFSR %#x SYNR0 %#x SYNR1 %#x sGFAR %#x%08x\n", when,
		    cam_bank, rd(cam_cb + 0x58), rd(cam_cb + 0x64), rd(cam_cb + 0x60), rd(cam_cb + 0x68), rd(cam_smmu + 0x48),
		    rd(cam_smmu + 0x50), rd(cam_smmu + 0x54), rd(cam_smmu + 0x44), rd(cam_smmu + 0x40));
	}
}

static void
path_buffer(void)
{
	const uint8_t *b = (const uint8_t *)cam_buf;
	uint32_t changed = 0, last = 0;
	char text[180];
	int n = 0;

	flush_dcache64((addr64_t)cam_buf, cam_bytes, FALSE);    /* our lines out: what the bus wrote is read from memory */
	for (uint32_t i = 0; i < cam_bytes; i++) {
		if (b[i] != CAM_FILL) {
			changed++;
			last = i;
		}
	}
	say("buffer: %u of %u bytes written (the last at %#x; one frame = %u)\n", changed, cam_bytes, last, TP_FRAME);
	for (uint32_t row = 0; row < TP_H; row += TP_H / 4) {
		n = snprintf(text, sizeof(text), "line %3u:", row);
		for (uint32_t x = 0; x < TP_LINE; x += TP_LINE / 16) {
			n += snprintf(text + n, sizeof(text) - (size_t)n, " %02x%02x", b[row * TP_LINE + x], b[row * TP_LINE + x + 1]);
		}
		say("buffer %s\n", text);
	}
}

static void
path_stop(void)
{
	wr(tpg + TPG_CTRL_CMD, 0);                              /* test off */
	wr(lite + IFE_WM0 + WM_CFG, 0);
	wr(lite + CSID_RDI0 + CSID_PATH_CTRL, 0);
	wr(lite + CSID_RDI0 + CSID_PATH_CFG0, rd(lite + CSID_RDI0 + CSID_PATH_CFG0) & ~(1u << 31));
	wr(lite + CSID_RUP_CMD, 0x100);
	wr(lite + CSID_RUP_AUP_CMD, 1);
	us(100);
	wr(lite + CSID_RX_CFG0, 0);
	wr(lite + CSID_RX_CFG1, 0);
}

/*
 * Variants tried one after the other in one boot (runs 1 / 2, 21:36 / 21:45: D-PHY 4 lanes with the receiver's RUP/AUP
 * latch gave SOT on all 4 lanes, lane MISRs stuck at 0xa5a5a5a5, 0 packets): 0 = that again; 1 = no latch; 2 = C-PHY 3
 * lanes ("CPHY_TPG"), no latch; then CSIPHY 0's clocks on (tpg13's phy-id is 0) and 3 = as 1, 4 = as 2.
 */
#define PATH_VARIANTS           5u

static uint32_t
path_run(unsigned v)
{
	vm_offset_t rdi = lite + CSID_RDI0, wm = lite + IFE_WM0;
	uint32_t frame_incr = ((TP_FRAME + 4095u) & ~4095u), packets;
	bool cphy = v == 2 || v == 4, latch = v == 0;
	uint32_t lanes = cphy ? 3 : 4;

	say("---- variant %u: %s %u lanes, RUP/AUP latch %s%s ----\n", v, cphy ? "C-PHY" : "D-PHY", lanes, latch ? "on" : "off",
	    v >= 3 ? ", CSIPHY 0 clocks on" : "");

	/* CSID-lite: interrupt statuses cleared, a complete reset (cam_ife_csid_ver2_enable_hw / internal_reset) */
	wr(lite + CSID_TOP_IRQ_CLEAR, 0xffffffff);
	wr(lite + CSID_RX_IRQ_CLEAR, 0xfffffff);
	wr(lite + CSID_RDI0_IRQ_CLEAR, 0x7fff);
	wr(lite + CSID_IRQ_CMD, 1);
	wr(lite + CSID_TOP_IRQ_MASK, 1);                       /* the reset's "done" */
	wr(lite + CSID_RESET_CFG, 1u << 4 | 1u);                /* complete CSID, immediately */
	wr(lite + CSID_RESET_CMD, 1);                           /* hardware reset */
	for (int i = 0; i < 100 && !(rd(lite + CSID_TOP_IRQ_STATUS) & 1); i++) {
		us(10);
	}
	say("CSID-lite reset: top status %#x (%s)\n", rd(lite + CSID_TOP_IRQ_STATUS),
	    (rd(lite + CSID_TOP_IRQ_STATUS) & 1) ? "done" : "NOT DONE");
	wr(lite + CSID_TOP_IRQ_CLEAR, 0xffffffff);
	wr(lite + CSID_IRQ_CMD, 1);
	/* the statuses latch only what is unmasked; nobody listens to the line (no handler: the GIC keeps it off) */
	wr(lite + CSID_TOP_IRQ_MASK, 0xffffffff);
	wr(lite + CSID_RX_IRQ_MASK, 0xfffffff);
	wr(lite + CSID_RDI0_IRQ_MASK, 0x7fff);

	/* receiver: from TPG 1 (mux on), 4 lanes 0-3, D-PHY; ECC correction, MISR, RUP/AUP latch (enable_csi2) */
	wr(lite + CSID_RX_CFG0, (cphy ? 0x210u : 0x3210u) << 4 | (lanes - 1) | (cphy ? 1u : 0u) << 24 | 1u << 28 | 1u << 27);
	wr(lite + CSID_RX_CFG1, 1u << 0 | 1u << 6 | (latch ? 1u << 13 : 0));
	/* the first long / short packet headers captured, any VC / DT (diagnostics; rx_capture_config's fields) */
	wr(lite + CSID_RX_CAPTURE_CTRL, 1u << 0 | 1u << 1);

	/* RDI 0: VC 0, DT 0x2b, payload only (decode 0xf), timestamps on (strobe 2); then enabled (init_config_rdi_path) */
	wr(rdi + CSID_PATH_CFG0, 0u << 22 | TP_DT << 16 | 0xfu << 12 | 1u << 6 | 2u << 8);
	wr(rdi + CSID_PATH_CFG0, rd(rdi + CSID_PATH_CFG0) | 1u << 31);

	/* IFE-lite: its statuses cleared and unmasked; write master 0 (bus ver3 start_wm_util / update_wm / config_rdi_wm) */
	wr(lite + IFE_TOP + IFE_TOP_IRQ_CLEAR0, 0xffffffff);
	wr(lite + IFE_TOP + IFE_TOP_IRQ_CMD, 1);
	wr(lite + IFE_TOP + IFE_TOP_IRQ_MASK0, 0x30000);       /* RDI 0 SOF / EOF */
	wr(lite + IFE_BUS + IFE_BUS_IRQ_CLEAR0, 0xffffffff);
	wr(lite + IFE_BUS + IFE_BUS_IRQ_CMD, 1);
	wr(lite + IFE_BUS + IFE_BUS_IRQ_MASK0, 0xd0000000u | 1u << 16);   /* errors + composite group 1 (RDI 0) done */
	wr(wm + WM_PACKER_CFG, 0);                              /* PLAIN128 */
	wr(wm + WM_MMU_PREFETCH_CFG, 1);
	wr(wm + WM_MMU_PREFETCH_MAX, 0xffffffff);
	wr(wm + WM_IMAGE_CFG0, TP_H << 16 | ((TP_LINE + 15u) / 16u));    /* width in 16-byte units */
	wr(wm + WM_IMAGE_CFG1, 0);
	wr(wm + WM_IMAGE_CFG2, TP_LINE);                        /* stride */
	wr(wm + WM_IRQ_SUBSAMPLE_PERIOD, 0);
	wr(wm + WM_IRQ_SUBSAMPLE_PATTERN, 1);
	wr(wm + WM_IMAGE_ADDR, (uint32_t)(CAM_IOVA >> 8));
	wr(wm + WM_ADDR_CFG, (uint32_t)(CAM_IOVA & 0xff));
	wr(wm + WM_FRAME_INCR, frame_incr >> 8);
	wr(wm + WM_CFG, 1);                                     /* line based, on */

	/* the register update reaches the IFE through the CSID (split RUP / AUP: RDI 0 = 0x100), then RDI 0 resumes */
	wr(lite + CSID_RUP_CMD, 0x100);
	wr(lite + CSID_AUP_CMD, 0x100);
	wr(lite + CSID_RUP_AUP_CMD, 1);
	wr(rdi + CSID_PATH_CTRL, 1);                            /* resume at a frame boundary */
	if (v == 0) {
		path_status("armed");
	}

	/* TPG 1 (tpg_hw_v_1_4: reset, VC 0 / DT 0, global, test on) */
	wr(tpg + TPG_CTRL, 0);
	wr(tpg + TPG_TOP_IRQ_MASK, 0);
	wr(tpg + TPG_TOP_IRQ_CLEAR, 1);
	wr(tpg + TPG_IRQ_CMD, 1);
	wr(tpg + TPG_CTRL_CMD, 1);                              /* hardware reset */
	us(100);
	wr(tpg + TPG_VC0_DT0_CFG0, TP_W << 16 | TP_H);
	wr(tpg + TPG_VC0_DT0_CFG1, TP_DT);
	wr(tpg + TPG_VC0_DT0_CFG2, 2u << 28 | 0x8u);            /* RAW10, colour bars */
	wr(tpg + TPG_VC0_COLOR_BARS, 0);
	wr(tpg + TPG_VC0_HBI, 0x800);
	wr(tpg + TPG_VC0_VBI, 0x400);
	wr(tpg + TPG_VC0_THROTTLE, 0);
	wr(tpg + TPG_VC0_LFSR_SEED, 0x12345678);
	wr(tpg + TPG_VC0_CFG0, TP_FRAMES << 16 | 0u << 8 | 0u);  /* frames, one data type, VC 0 */
	wr(tpg + TPG_TOP_IRQ_MASK, 3);
	wr(tpg + TPG_CTRL, 0u << 30 | (lanes - 1) << 4 | 0u << 6 | (cphy ? 1u : 0u) << 3 | 0x0au << 16);  /* 1 VC, lanes, frame interleave, PHY */
	say("TPG written: ctrl %#x vc0 cfg0 %#x hbi %#x vbi %#x dt0 %#x %#x %#x\n", rd(tpg + TPG_CTRL), rd(tpg + TPG_VC0_CFG0),
	    rd(tpg + TPG_VC0_HBI), rd(tpg + TPG_VC0_VBI), rd(tpg + TPG_VC0_DT0_CFG0), rd(tpg + TPG_VC0_DT0_CFG1),
	    rd(tpg + TPG_VC0_DT0_CFG2));
	/*
	 * configure_global_configs()'s handshake (run 1, 21:36: one "test on" alone gave the register update -- irq 0x2 -- but
	 * no frame: SOT on the 4 lanes, 0 packets): test on, test off, wait for the register update, test on again
	 */
	wr(tpg + TPG_CTRL_CMD, 1u << 4);
	wr(tpg + TPG_CTRL_CMD, 0);
	for (int i = 0; i < 1000 && !(rd(tpg + TPG_TOP_IRQ_STATUS) & 2); i++) {
		us(10);
	}
	say("TPG handshake: irq %#x (%s)\n", rd(tpg + TPG_TOP_IRQ_STATUS), (rd(tpg + TPG_TOP_IRQ_STATUS) & 2) ? "update done" : "NO UPDATE");
	wr(tpg + TPG_TOP_IRQ_CLEAR, rd(tpg + TPG_TOP_IRQ_STATUS));
	wr(tpg + TPG_IRQ_CMD, 1);
	wr(tpg + TPG_CTRL_CMD, 1u << 4);                        /* test on */
	ms(300);
	path_status("+300 ms");
	packets = rd(lite + CSID_RX_TOTAL_PKTS);
	path_stop();
	say("variant %u: %u packets\n", v, packets);
	return packets;
}

static void
csiphy0_clocks(void)
{
	static const struct rcg timer = { "csi0phytimer", 0x20000, 3 /* PLL0 odd = 400 MHz */, 2, 400 };

	(void)camcc_rcg(&timer);
	(void)camcc_branch(0x20018, "csi0phytimer");
	(void)camcc_branch(0x2001c, "csiphy0");
}

static void
path_try(void)
{
	uint32_t packets = 0;

	for (unsigned v = 0; v < PATH_VARIANTS && packets == 0; v++) {
		if (v == 3) {
			csiphy0_clocks();
		}
		packets = path_run(v);
	}
	path_status("stopped");
	path_buffer();
}

/* ---- stage 5: the front OV50M -> CSIPHY 4 -> CSID-lite 0 -> IFE-lite 0 -> memory ---- */
/*
 * What HyperOS does, captured 11-12 22:00-22:08 (work/cam-scripts/android-cam-i2c.sh; logs/android-cam/i2c/): the sensor
 * table (hakios.cam8_ov50m_front.h, generated by mkseq.py: 633 I2C writes from 0x1001 / reset to just before stream on;
 * mode 4096 x 3072 RAW10, VTS 5000) and the driver's own CSIPHY lines (PHY 4, D-PHY, 4 lanes, lane_assign 0x3210,
 * lane_enable 0xd5, 2.5 Gbps a lane, settle count 42, cphy_rx + csi4phytimer 400 MHz, AON-capable PHY routed to the main
 * path). CSIPHY sequence and tables: camera-kernel cam_csiphy_core.c (START_DEV: AON select in CPAS -> enable_hw with its
 * reset -> refgen poll -> common registers -> config_dev: lane selection, data lanes, clock lane -> irq masks -> reset
 * exit) with cam_csiphy_2_4_0_hwreg.h. Supplies of csiphy4 (dt): csi-vdd-1p2 = pmh0101 L9 (L9B_E0) 1.2 V 14.66 mA,
 * csi-vdd-0p9 = pmh0110_d L3 (L3D_E0) 0.88 V 151 mA.
 */
#include "camera_sm8850_ov50m_front.h"

#include "camera_sm8850_ov50m_ultra.h"
#include "camera_sm8850_mode43.h"       /* (12-03: the back three's 4:3 photo mode; work/cam-scripts/mk43.py) */
#include "camera_sm8850_stx9500u_wide.h"
#include "camera_sm8850_s5kgn8_tele.h"

#define CSIPHY0_PHYS            0x09523000UL    /* CSIPHY n at + 0x2000 n */
#define CSIPHY_SIZE             0x2000UL
#define PHY_RESET               0x1000
#define PHY_LANE_ENABLE         0x1014
#define PHY_REFGEN_STATUS       0x1184
#define PHY_IRQ_STATUS0         0x1138
#define CPAS_AON_CAM_SEL0       0x1e0           /* aon_cam_sel_offset[0]: the front sensor's AON id 0; bit 0 cam, bit 8 mclk */

/*
 * Each camera as HyperOS streams it (11-13 captures: logs/android-cam/back, tele, phydump; the sensors' "res_info"
 * lines: the back three in 4096 x 2304 30 fps, the front in 4096 x 3072), and each CSIPHY's own values from HyperOS's
 * full register dumps (en_full_phy_reg_dump, work/cam-scripts/phydump.py; PHY 4's matched cam8's own programming
 * register for register): D-PHY lanes differ by data rate in 0x04 / 0x10 / 0x14 only; C-PHY trios (0x200, 0x600, 0xa00)
 * in the settle count 0x0c and 0x78 / 0x8c.
 *   front   OV50M     PHY 4 D-PHY 4 lanes 2.5 Gbps     settle 42  0x0c 0x52 0x60
 *   ultra   OV50M     PHY 2 D-PHY 4 lanes 2.3424 Gbps  settle 42  0x2c 0x72 0x20
 *   wide    STX9500U  PHY 1 C-PHY 3 trios 7.88 Gsps    settle 20  0x78 0x0f  0x8c 0x38
 *   tele    S5KGN8    PHY 0 C-PHY 3 trios 6.404 Gsps   settle 32  0x78 0x1c  0x8c 0x5c
 * Exposure: AE_OV = the OV50M's group hold 0x3208, VTS 0x380e, exposure 0x3500 (3 bytes), gain 0x3508 (0x100 = 1x);
 * AE_SC = the STX9500U's group hold 0x3800 (0x00 ... 0x10, 0x60), VTS 0x320e, exposure 0x3e00 (20 bits, lines), gain
 * 0x3e08 (2 bytes, its scale unknown: kept at HyperOS's); AE_SMIA = the S5KGN8's 0x0104 hold, frame lines 0x0340,
 * coarse time 0x0202, analog gain 0x0204 (0x20 = 1x) -- each as HyperOS writes them a frame.
 */
enum { AE_OV, AE_SC, AE_SMIA };

struct cam_link {
	const char *name;
	const struct sensor *s;
	const uint8_t *table;
	unsigned table_size;
	uint32_t ios;                   /* the frames' "sensor" (hakios.camera.h: 0 macro, 1 wide, 2 front, 3 ultra; 4 tele) */
	uint8_t phy, cphy, lanes, settle;
	uint16_t lane_cfg;              /* the CSID's lane assignment */
	uint8_t lane_en;                /* the PHY's lane enable (0x1014) */
	uint8_t v[3];                   /* D-PHY 0x04, 0x10, 0x14; C-PHY 0x78, 0x8c */
	const char *vdd09;              /* the PHY's csi-vdd-0p9 */
	uint16_t w, h;
	uint8_t bayer;
	uint8_t ae;
	uint16_t id_reg, id;
	uint32_t vts, vts_max, exp, gain, gain_unity, gain_max, margin;
	const char *chip;               /* (12377) the frames' chip: components/camera's fw/camera-<chip>.isp */
	uint8_t upside_down;            /* (12377) the frames' upside_down: 16.5's camera_device.c turned the front only */
	const uint8_t *t43;             /* (12-03) the 4:3 photo mode written after the table (4096 x 3072; 0: none) */
	unsigned t43_size;
};

static const struct cam_link links[] = {
	{ "front OV50M", &sensors[0], ov50m_front_init, sizeof(ov50m_front_init), 2, 4, 0, 4, 42, 0x3210, 0xd5,
	  { 0x0c, 0x52, 0x60 }, "L3D_E0", 4096, 3072, 0, AE_OV, 0x300b, 0x504d, 5000, 15000, 0x5dc, 0x5c8, 0x100, 0x3fc0, 20, "OV50M", 1 /* (as 16.5; 27's preview was upside down for its missing flip, 11-25) */ },
	{ "ultra-wide OV50M", &sensors[1], ov50m_ultra_init, sizeof(ov50m_ultra_init), 3, 2, 0, 4, 42, 0x3210, 0xd5,
	  { 0x2c, 0x72, 0x20 }, "L3D_E0", 4096, 2304, 0, AE_OV, 0x300b, 0x504d, 5130, 15390, 0x200, 0x100, 0x100, 0x3fc0, 20, "OV50M", 0,
	  ov50m_ultra_43, sizeof(ov50m_ultra_43) },
	{ "wide STX9500U", &sensors[2], stx9500u_wide_init, sizeof(stx9500u_wide_init), 1, 1, 1, 3, 20, 0x210, 0x2a,
	  /*
	   * (12-03) the wide's gain 0x3e08:0x3e09 is LINEAR (HyperOS's AE in logs/android-cam/back/cam-kmsg.txt trades it against
	   * the exposure with exposure x gain continuous), its table's start 0x0080, HyperOS's own range 0x037e .. 0x1f2d. Until
	   * now held at 0x1e6e (unity = most): ~60x the start, the picture overexposed in daylight (owner 12-03). Unity 0x0080,
	   * most 0x1f00.
	   */
	  { 0x0f, 0x38, 0 }, "L3I_E0", 4096, 2304, 0, AE_SC, 0x3107, 0xb77d, 7940, 7940 /* cam8c1: stalled at 23820 */, 7904, 0x1e6e, 0x0080, 0x1f00, 36, "STX9500U", 0,
	  stx9500u_wide_43, sizeof(stx9500u_wide_43) },
	{ "tele S5KGN8", &sensors[3], s5kgn8_tele_init, sizeof(s5kgn8_tele_init), 4, 0, 1, 3, 32, 0x210, 0x2a,
	  { 0x1c, 0x5c, 0 }, "L3I_E0", 4096, 2304, 3 /* BGGR (cam8c4 10:24, tentative) */, AE_SMIA, 0x0000, 0x08e8, 9233, 27699, 5548, 0xe1, 0x20, 0x200, 16, "S5KGN8", 0,
	  s5kgn8_tele_43, sizeof(s5kgn8_tele_43) },
};
#define NLINKS          (sizeof(links) / sizeof(links[0]))
/* (12377) Darwin's back and front camera, as the frames' sensor numbers (links[].ios): the wide, the front */
#define DARWIN_BACK     1
#define DARWIN_FRONT    2

static const struct cam_link *cur = &links[0];

/*
 * (12-03) boot-arg cam8_43=0|1 (default 1): the back sensors in HyperOS's 4:3 photo mode, 4096 x 3072 (the 16:9 tables'
 * 4096 x 2304 lost a quarter of the height: iOS's 4:3 pictures were cut from it, every camera ~1.33x too tight -- owner)
 */
static uint32_t cam_43 = 1;
#define MODE43                  (cam_43 && cur->t43 != NULL)
#define SN_W                    ((uint32_t)cur->w)
#define SN_H                    ((uint32_t)(MODE43 ? 3072u : cur->h))
#define SN_LINE                 (SN_W * 5u / 4u)        /* RAW10: 5120 bytes */
#define SN_BYTES                (SN_LINE * SN_H)         /* the current camera's frame */
#define SN_FRAME                (4096u * 5u / 4u * 3072u) /* a buffer: the largest frame, 15 MB (8 slots of 2 MB) */

/* default, settle count low byte, skew (written 0: no skew calibration), 2nd clock lane (skipped); the link's v[0..2] */
enum { PD, PS, PK, PC, PV0, PV1, PV2 };

struct phy_reg {
	uint16_t off;
	uint8_t val, kind;
	uint16_t delay_us;
};

static const struct phy_reg phy_2ph[] = {
	{ 0x0094, 0x00, PD, 0 }, { 0x00A0, 0x00, PD, 0 }, { 0x0090, 0x0F, PD, 0 }, { 0x0098, 0x08, PD, 0 },
	{ 0x0094, 0x07, PD, 0xd1 }, { 0x0030, 0x00, PD, 0 }, { 0x0028, 0x0A, PC, 0 }, { 0x0000, 0x8C, PD, 0 },
	{ 0x0038, 0xFE, PD, 0 }, { 0x002C, 0x01, PD, 0 }, { 0x0034, 0x0F, PD, 0 }, { 0x001C, 0x0A, PD, 0 },
	{ 0x0014, 0x60, PV2, 0 }, { 0x003C, 0xB8, PD, 0 }, { 0x0004, 0x0C, PV0, 0 }, { 0x0020, 0x00, PD, 0 },
	{ 0x0008, 0x19, PS, 0 }, { 0x0010, 0x52, PV1, 0 }, { 0x0094, 0xD7, PK, 0 }, { 0x005C, 0x54, PK, 0 },
	{ 0x0060, 0xFD, PK, 0 }, { 0x0064, 0x7F, PK, 0 },
};

/*
 * A C-PHY trio (csiphy_3ph_v2_4_0_reg, then the data-rate table's rows in its order, with the values HyperOS's
 * "csiphy-v2.4.0-2" PHYs read back: AFE 0x68 0xf1, 0x6c 0x07, 0x74 0x03; CDR 0x78 and 0x8c the link's; 0x08 / 0x10 /
 * 0x14 zero; the settle count in 0x0c).
 */
static const struct phy_reg phy_3ph[] = {
	{ 0x0094, 0x0D, PD, 0 }, { 0x00F4, 0x00, PD, 0 }, { 0x00F8, 0x00, PD, 0 }, { 0x00FC, 0x00, PD, 0 },
	{ 0x00F0, 0xEF, PD, 0xd3 }, { 0x0004, 0x00, PD, 0 }, { 0x00E4, 0x00, PD, 0 }, { 0x00E8, 0x7F, PD, 0 },
	{ 0x00EC, 0x7F, PD, 0 }, { 0x0018, 0x3E, PD, 0 }, { 0x001C, 0x41, PD, 0 }, { 0x0020, 0x41, PD, 0 },
	{ 0x0024, 0x7F, PD, 0 }, { 0x0028, 0x00, PD, 0 }, { 0x002C, 0x00, PD, 0 }, { 0x0064, 0x01, PD, 0 },
	{ 0x0044, 0xB2, PD, 0 }, { 0x0110, 0x35, PD, 0 }, { 0x00BC, 0xD0, PD, 0 }, { 0x0054, 0x00, PD, 0 },
	{ 0x0040, 0x00, PD, 0 }, { 0x0060, 0xA8, PD, 0 }, { 0x0084, 0x00, PD, 0 }, { 0x0090, 0x02, PD, 0 },
	{ 0x0068, 0xF1, PD, 0 }, { 0x006C, 0x07, PD, 0 }, { 0x0070, 0x00, PD, 0 }, { 0x0074, 0x03, PD, 0 },
	{ 0x0078, 0x00, PV0, 0 }, { 0x0088, 0x00, PD, 0 }, { 0x008C, 0x00, PV1, 0 }, { 0x0090, 0x02, PD, 0 },
	{ 0x000C, 0x00, PS, 0 }, { 0x0008, 0x00, PD, 0 }, { 0x0010, 0x00, PD, 0 }, { 0x0014, 0x00, PD, 0 },
};

static vm_offset_t phy;

static void
phy_regs(uint32_t base, const struct phy_reg *t, unsigned n)
{
	for (unsigned i = 0; i < n; i++) {
		const struct phy_reg *r = &t[i];
		uint32_t v;

		switch (r->kind) {
		case PC:
			continue;
		case PS:
			v = cur->settle;
			break;
		case PK:
			v = 0;
			break;
		case PV0: case PV1: case PV2:
			v = cur->v[r->kind - PV0];
			break;
		default:
			v = r->val;
			break;
		}
		wr(phy + base + r->off, v);
		if (r->delay_us) {
			us(r->delay_us);
		}
	}
}

static void
phy_lane(uint32_t base, bool clock_lane)
{
	phy_regs(base, phy_2ph, sizeof(phy_2ph) / sizeof(phy_2ph[0]));
	if (clock_lane) {
		/* csiphy_2ph_v2_4_0_clk_ln_reg: 0x28 = CLK_EN_SEL (bit 2, primary clock lane), then three plain ones */
		wr(phy + base + 0x0028, 1u << 2);
		wr(phy + base + 0x0000, 0x80);
		wr(phy + base + 0x000C, 0xFF);
		wr(phy + base + 0x0038, 0x1F);
	}
}

/*
 * The current camera's CSIPHY (cur->phy): supplies (dt: csi-vdd-1p2 = L1D_E0 on every PHY -- cam8 had voted L9B_E0 for
 * PHY 4, kept as it works; csi-vdd-0p9 = L3I_E0 for PHY 0 / 1, L3D_E0 for 2 / 4), PHY 4's AON select, its timer
 * (csiNphytimer RCG 400 MHz) and branches, then cam_csiphy_core.c's START_DEV as for PHY 4 before, D-PHY or C-PHY.
 * A PHY's registers are mapped once (the mappings kept: a camera switch maps another).
 */
static bool
csiphy_on(void)
{
	static const struct supply vdd12_old = { "csi-vdd-1p2", "L9B_E0", 1200, true, 0, 0, true };
	static const struct supply vdd12 = { "csi-vdd-1p2", "L1D_E0", 1200, true, 0, 0, true };
	static const uint32_t timer_rcg[5] = { 0x20000, 0x20024, 0x20044, 0x20064, 0x20084 };
	static const uint32_t timer_branch[5] = { 0x20018, 0x2003c, 0x2005c, 0x2007c, 0x2009c };
	static const uint32_t phy_branch[5] = { 0x2001c, 0x20040, 0x20060, 0x20080, 0x200a0 };
	static const char *const timer_names[5] = { "csi0phytimer", "csi1phytimer", "csi2phytimer", "csi3phytimer",
		                                    "csi4phytimer" };
	static vm_offset_t mapped[5];
	static const uint16_t irq_mask_regs[] = { 0x102c, 0x1030, 0x1034, 0x1038, 0x103c, 0x1040, 0x1044, 0x1048, 0x104c, 0x1050,
		                                  0x1054 };
	static const uint8_t irq_mask_vals[] = { 0xff, 0xff, 0xfb, 0xff, 0x7f, 0xff, 0xff, 0xef, 0xff, 0xff, 0xff };
	struct supply vdd09 = { "csi-vdd-0p9", cur->vdd09, 880, true, 0, 0, true };
	struct rcg timer = { timer_names[cur->phy], timer_rcg[cur->phy], 3 /* PLL0 odd = 400 MHz */, 2, 400 };
	unsigned n = cur->phy;

	if ((n == 4 && !supply(&vdd12_old, true)) || !supply(&vdd12, true) || !supply(&vdd09, true)) {
		return false;
	}
	if (n == 4) {
		/* the PHY to the main path (__csiphy_cpas_configure_for_main_or_aon): cam_sel and mclk_sel bits cleared */
		uint32_t aon = rd(cpas + CPAS_AON_CAM_SEL0);

		wr(cpas + CPAS_AON_CAM_SEL0, aon & ~(1u << 0 | 1u << 8));
		say("CPAS AON select 0 (%#x): %#x -> %#x (Android read 257 = 0x101 before clearing)\n", CPAS_AON_CAM_SEL0, aon,
		    rd(cpas + CPAS_AON_CAM_SEL0));
	}
	if (!camcc_rcg(&timer) || !camcc_branch(timer_branch[n], timer_names[n]) || !camcc_branch(phy_branch[n], "csiphy")) {
		return false;
	}
	if (mapped[n] == 0) {
		mapped[n] = ml_io_map(CSIPHY0_PHYS + 0x2000UL * n, CSIPHY_SIZE);
	}
	phy = mapped[n];
	wr(phy + PHY_RESET, 0x01);                              /* reset enter (cam_csiphy_reset) */
	us(20);
	for (int i = 0; i < 20 && !(rd(phy + PHY_REFGEN_STATUS) & (1u << 7)); i++) {
		us(500);
	}
	say("CSIPHY %u (%s): refgen status %#x (%s)\n", n, cur->cphy ? "C-PHY" : "D-PHY", rd(phy + PHY_REFGEN_STATUS),
	    (rd(phy + PHY_REFGEN_STATUS) & (1u << 7)) ? "ready" : "NOT READY");
	/* common registers (csiphy_common_reg_2_4_0: 0x108c 0x00 for D-PHY, 0x0e for C-PHY) */
	wr(phy + 0x1084, 0x00);
	wr(phy + 0x108C, cur->cphy ? 0x0E : 0x00);
	us(1);
	wr(phy + 0x101C, 0x7A);
	wr(phy + 0x1018, 0x01);
	/* config_dev: lane selection, then the data lanes and the clock lane / the three trios */
	wr(phy + PHY_LANE_ENABLE, rd(phy + PHY_LANE_ENABLE) | cur->lane_en);
	if (cur->cphy) {
		for (uint32_t t = 0; t < 3; t++) {
			phy_regs(0x200u + 0x400u * t, phy_3ph, sizeof(phy_3ph) / sizeof(phy_3ph[0]));
		}
	} else {
		for (uint32_t l = 0; l < 4; l++) {
			phy_lane(0x400u * l, false);
		}
		phy_lane(0xE00, true);
	}
	for (unsigned i = 0; i < sizeof(irq_mask_regs) / sizeof(irq_mask_regs[0]); i++) {
		wr(phy + irq_mask_regs[i], irq_mask_vals[i]);
	}
	us(100);
	wr(phy + PHY_RESET, cur->cphy ? 0x0E : 0x02);          /* reset exit (csiphy_reset_exit_reg_2_4_0) */
	us(10);
	if (cur->cphy) {
		say("CSIPHY %u configured: lane enable %#x, reset %#x, trio settle %#x %#x %#x, cdr %#x %#x\n", n,
		    rd(phy + PHY_LANE_ENABLE), rd(phy + PHY_RESET), rd(phy + 0x20c), rd(phy + 0x60c), rd(phy + 0xa0c),
		    rd(phy + 0x278), rd(phy + 0x28c));
	} else {
		say("CSIPHY %u configured: lane enable %#x, reset %#x, lane 0 settle %#x, clock lane %#x\n", n,
		    rd(phy + PHY_LANE_ENABLE), rd(phy + PHY_RESET), rd(phy + 0x0008), rd(phy + 0x0E00));
	}
	return true;
}

/*
 * CAMNOC RT (cpas reg cam_camnoc_rt 0x9405000; cpastop_v1080_100.h): the IFE-lite's port "RT1-TFE_DS_PDAF_FD_AND_IFE_LITE"
 * static QoS as CPAS powers it on (priority LUT, urgency, danger / safe LUTs), the sideband manager's fault enable +
 * status (0x240 / 0x248: port 0 = slave error), the error logger (mainctl 0x8 = 1, errvld 0x10, errlog0-3 0x20-0x3c),
 * and CPAS top's Q-channel status of the RT / NRT CAMNOC (0xf0 / 0xf8, bit 0 = QACCEPTN).
 */
#define CAMNOC_RT_PHYS          0x09405000UL
static vm_offset_t camnoc;

static void
camnoc_rt_on(void)
{
	camnoc = ml_io_map(CAMNOC_RT_PHYS, 0x10000);
	say("CAMNOC RT before: qchannel rt %#x nrt %#x | sbm %#x errvld %#x | RT1 prio %#x %#x urg %#x danger %#x safe %#x\n",
	    rd(cpas + 0xf0), rd(cpas + 0xf8), rd(camnoc + 0x248), rd(camnoc + 0x10), rd(camnoc + 0x2e30), rd(camnoc + 0x2e34),
	    rd(camnoc + 0x2e38), rd(camnoc + 0x2e40), rd(camnoc + 0x2e48));
	wr(camnoc + 0x2e30, 0x55544444);
	wr(camnoc + 0x2e34, 0x66666665);
	wr(camnoc + 0x2e38, 0x00001c40);
	wr(camnoc + 0x2e40, 0xffffff00);
	wr(camnoc + 0x2e48, 0x0000000f);
	wr(camnoc + 0x240, rd(camnoc + 0x240) | 0x7);
	wr(camnoc + 0x8, 0x1);
}

static void
camnoc_status(const char *when)
{
	if (camnoc) {
		say("%s: CAMNOC RT qchannel %#x | sbm status %#x | errvld %#x log %#x %#x %#x %#x %#x %#x\n", when, rd(cpas + 0xf0),
		    rd(camnoc + 0x248), rd(camnoc + 0x10), rd(camnoc + 0x20), rd(camnoc + 0x24), rd(camnoc + 0x28),
		    rd(camnoc + 0x2c), rd(camnoc + 0x30), rd(camnoc + 0x34));
	}
}

/*
 * The IFE-lite's own debug state (cam8=5 runs 1-6: WM0 overflowed and never wrote): WM0 debug_status_0 / _1 (with
 * debug_status_cfg = 11 << 8 as start_wm does; _1 = constraint-violation flags: bit 0-3 PPC, 4-13 pack format, 14-18
 * UBWC, 19 frame mode, 20 index mode, 21-24 address alignment, ... -- cam_tfe_common_reg_v1.h's list), the address
 * statuses (last consumed, last frame, FIFO count, current), the bus's CCIF / overflow / image-size statuses, the bus
 * debug status top for selects 0-7, and the top's five debug registers (top_debug_cfg 0x3dc = 3).
 */
static void
ife_debug(const char *when)
{
	vm_offset_t wm = lite + IFE_WM0, bus = lite + IFE_BUS, top = lite + IFE_TOP;
	uint32_t sel[8];

	for (uint32_t s = 0; s < 8; s++) {
		wr(bus + 0xf0, s);
		sel[s] = rd(bus + 0xf4);
	}
	wr(bus + 0xf0, 0);
	say("%s: WM0 dbg %#x cons %#x | addr consumed %#x frame %#x fifo %#x current %#x\n", when, rd(wm + 0x80), rd(wm + 0x84),
	    rd(wm + 0x90), rd(wm + 0x94), rd(wm + 0x98), rd(wm + 0x9c));
	say("%s: bus ccif %#x ovf %#x size %#x | top dbg sel0-7 %#x %#x %#x %#x %#x %#x %#x %#x\n", when, rd(bus + 0x64),
	    rd(bus + 0x68), rd(bus + 0x70), sel[0], sel[1], sel[2], sel[3], sel[4], sel[5], sel[6], sel[7]);
	say("%s: IFE top debug %#x %#x %#x %#x %#x | cfg %#x core_cfg0 %#x\n", when, rd(top + 0x38c), rd(top + 0x390),
	    rd(top + 0x394), rd(top + 0x398), rd(top + 0x39c), rd(top + 0x3dc), rd(top + 0x114));
}

/* the PHY's whole register file, non-zero ones (as HyperOS's en_full_phy_reg_dump: work/cam-scripts/phydump.py --ours) */
static void
csiphy_dump(const char *when)
{
	char text[190];
	int n = 0;

	for (uint32_t off = 0; off < CSIPHY_SIZE; off += 4) {
		uint32_t v = rd(phy + off);

		if (v != 0) {
			n += snprintf(text + n, sizeof(text) - (size_t)n, " %x=%x", off, v);
		}
		if (n > 150 || (off + 4 == CSIPHY_SIZE && n > 0)) {
			say("phydump %s %u:%s\n", when, cur->phy, text);
			n = 0;
		}
	}
}

static void
csiphy_status(const char *when)
{
	camnoc_status(when);
	ife_debug(when);
	if (cur->cphy) {
		/* each trio's status (cphy_lane_status 0x358 / 0x758 / 0xb58, low 5 bits: 0 or 8 = fine) and status0 (0x340) */
		say("%s: CSIPHY %u trios %#x %#x %#x status0 %#x %#x %#x | irq %#x %#x %#x %#x\n", when, cur->phy, rd(phy + 0x358),
		    rd(phy + 0x758), rd(phy + 0xb58), rd(phy + 0x340), rd(phy + 0x740), rd(phy + 0xb40), rd(phy + PHY_IRQ_STATUS0),
		    rd(phy + PHY_IRQ_STATUS0 + 4), rd(phy + PHY_IRQ_STATUS0 + 8), rd(phy + PHY_IRQ_STATUS0 + 12));
		return;
	}
	/* status0 of each lane (+0xC0, the 2-phase status base) and the common interrupt statuses */
	say("%s: CSIPHY %u lanes %#x %#x %#x %#x clk %#x | irq %#x %#x %#x %#x\n", when, cur->phy, rd(phy + 0x00C0),
	    rd(phy + 0x04C0), rd(phy + 0x08C0), rd(phy + 0x0CC0), rd(phy + 0x0EC0), rd(phy + PHY_IRQ_STATUS0),
	    rd(phy + PHY_IRQ_STATUS0 + 4), rd(phy + PHY_IRQ_STATUS0 + 8), rd(phy + PHY_IRQ_STATUS0 + 12));
}

/* one I2C write of n bytes from a 16-bit register on, by hand */
static bool
i2c_burst(uint8_t address, uint16_t reg, const uint8_t *data, unsigned n)
{
	bool ok;

	i2c_start();
	ok = i2c_write((uint8_t)(address << 1)) && i2c_write((uint8_t)(reg >> 8)) && i2c_write((uint8_t)reg);
	for (unsigned i = 0; ok && i < n; i++) {
		ok = i2c_write(data[i]);
	}
	i2c_stop();
	return ok;
}

static bool
sensor_table(uint8_t address, const uint8_t *t, unsigned size)
{
	unsigned writes = 0, bytes = 0, failed = 0, paused = 0;

	for (unsigned o = 0; o + 3 <= size;) {
		if (t[o] == 0xff && t[o + 1] == 0xff) {
			uint32_t pause = pause_max != 0 && t[o + 2] > pause_max ? pause_max : t[o + 2];

			ms(pause);
			paused += pause;
			o += 3;
			continue;
		}
		if (!i2c_burst(address, (uint16_t)(t[o] << 8 | t[o + 1]), t + o + 3, t[o + 2])) {
			if (failed++ == 0) {
				say("sensor: write %u (register 0x%04x, %u bytes) NOT acknowledged\n", writes, t[o] << 8 | t[o + 1], t[o + 2]);
			}
			if (writes == 0) {
				return false;
			}
		}
		writes++;
		bytes += t[o + 2];
		o += 3u + t[o + 2];
	}
	say("sensor: table written: %u writes, %u bytes, %u not acknowledged; %u ms of its pauses; I2C half-bit %u us\n", writes,
	    bytes, failed, paused, i2c_half_us);
	return failed == 0;
}

static int
sensor_up(const struct sensor *s)
{
	static const struct supply bob2 = { "BOB2", "B2B_E0", 3296, false, 2 };
	int on = 0;

	pin_out(s->reset, false);
	ms(1);
	if (!supply(&bob2, true)) {
		return -1;
	}
	ms(bob2.after_ms);
	for (; s->up[on].name != NULL; on++) {
		if (!supply(&s->up[on], true)) {
			power_down(s, on);
			return -1;
		}
		ms(s->up[on].after_ms);
	}
	(void)mclk(s->mclk, s->mclk_pin, true);
	ms(1);
	pin_out(s->reset, true);
	ms(s->reset_ms ? s->reset_ms : 10);
	sda_pin = s->sda;
	scl_pin = s->scl;
	line(sda_pin, true);
	line(scl_pin, true);
	half_bit();
	return on;
}

/* a 64 x 48 picture of the frame's brightness (the 8 high bits of RAW10, averaged), as hex lines for the PC */
static void
sensor_thumbnail(void)
{
	const uint8_t *b = (const uint8_t *)cam_buf;
	uint32_t changed = 0, sum = 0;
	char text[180];

	flush_dcache64((addr64_t)cam_buf, cam_bytes, FALSE);
	for (uint32_t i = 0; i < SN_BYTES; i += 64) {
		changed += b[i] != CAM_FILL;
	}
	say("frame: %u of %u sampled bytes written\n", changed, SN_BYTES / 64);
	for (uint32_t cy = 0; cy < 48; cy++) {
		int n = snprintf(text, sizeof(text), "thumb %02u:", cy);

		for (uint32_t cx = 0; cx < 64; cx++) {
			uint32_t acc = 0;

			for (uint32_t sy = 0; sy < 8; sy++) {
				const uint8_t *row = b + (cy * (SN_H / 48u) + sy * (SN_H / 384u)) * SN_LINE;

				for (uint32_t sx = 0; sx < 8; sx++) {
					uint32_t x = cx * 64u + sx * 8u;

					acc += row[(x / 4u) * 5u + (x % 4u)];
				}
			}
			sum += acc / 64u;
			n += snprintf(text + n, sizeof(text) - (size_t)n, "%02x", acc / 64u);
		}
		say("%s\n", text);
	}
	say("frame: mean of the picture %u (0-255)\n", sum / (64u * 48u));
}

/*
 * CPAS start's CAMNOC Q-channel handshake (cam_cpas_hw.c start -> cam_cpastop_qchannel_handshake(power_on, force);
 * cpastop_v1080_100.h: RT ctrl 0xec / status 0xf0, NRT 0xf4 / 0xf8, PDX 0x130 / 0x12c; status bit 0 = QACCEPTN):
 * wait for the accept; if it does not come, force (ctrl = 1) and wait again. cam8=5 run 7 (22:56): the IFE-lite's
 * RDI_0 debug field read V=1 R=0 (data valid, the bus not ready) -- a CAMNOC that never accepted its Q-channel would
 * refuse the write master, and would also explain run 5 (touching its registers reset the phone). Done after the
 * clocks CPAS lists and we had left off: camnoc_nrt_axi (0x212f8, from camnoc_rt_axi's root) and qdss_debug_xo (0x21330).
 */
static void
cpas_qchannels(void)
{
	static const struct { const char *name; uint16_t ctrl, status; } q[] = {
		{ "RT", 0xec, 0xf0 }, { "NRT", 0xf4, 0xf8 }, { "PDX", 0x130, 0x12c },
	};

	(void)camcc_branch(0x212f8, "camnoc_nrt_axi");
	(void)camcc_branch(0x21330, "qdss_debug_xo");
	for (unsigned i = 0; i < sizeof(q) / sizeof(q[0]); i++) {
		uint32_t before = rd(cpas + q[i].status), ctrl = rd(cpas + q[i].ctrl);
		bool forced = false;

		for (int t = 0; t < 100 && !(rd(cpas + q[i].status) & 1); t++) {
			us(10);
		}
		if (!(rd(cpas + q[i].status) & 1)) {
			wr(cpas + q[i].ctrl, 1);
			forced = true;
			for (int t = 0; t < 100 && !(rd(cpas + q[i].status) & 1); t++) {
				us(10);
			}
		}
		say("CAMNOC %s Q-channel: ctrl %#x status %#x -> ctrl %#x status %#x (%s%s)\n", q[i].name, ctrl, before,
		    rd(cpas + q[i].ctrl), rd(cpas + q[i].status), (rd(cpas + q[i].status) & 1) ? "ACCEPTED" : "NOT ACCEPTED",
		    forced ? ", forced" : "");
	}
}

/*
 * The whole frame for the computer (11-12 23:40, as hakios.nw.c's /dev/hakios-nwram): /dev/hakios-camframe reads a header
 * then the frame straight from the capture buffer (its pages are kept); read to its end once, it gives nothing more.
 * Userland: jb-persist.sh camframe_watch (boot-arg cam8 >= 5) sends it as camframe-HHMMSS.raw to the package keeper's
 * folder; the PC: work/cam-scripts/rawframe.py.
 */
struct cam_frame_head {
	char magic[8];                  /* "CAMFRM01" */
	uint32_t head_bytes, width, height, stride;
	uint32_t format;                /* 1 = RAW10, MIPI packed (4 pixels in 5 bytes) */
	uint32_t serial, vts, exposure, gain;
	uint64_t ms;
	char sensor[32];
};

static struct cam_frame_head cam_frame_head;
static size_t cam_frame_bytes;
static vm_offset_t cam_export;                  /* cam8=6: the frame the device reads (a copy; cam8=5 reads cam_buf) */
static volatile uint32_t cam_frame_state;       /* 0 none, 2 ready, 3 read to its end */
static bool cam_frame_fresh;
static int cam_frame_major = -1;

static int
cam_frame_open(__unused dev_t dev, __unused int flags, __unused int type, __unused struct proc *p)
{
	cam_frame_fresh = cam_frame_state == 2;
	return 0;
}

static int
cam_frame_close(__unused dev_t dev, __unused int flags, __unused int type, __unused struct proc *p)
{
	return 0;
}

static int
cam_frame_read(__unused dev_t dev, struct uio *uio, __unused int ioflag)
{
	off_t at = uio_offset(uio);
	size_t n, total = sizeof(cam_frame_head) + cam_frame_bytes;
	caddr_t from;

	if (cam_frame_state < 2 || !cam_frame_fresh || (cam_export == 0 && cam_buf == 0)) {
		return 0;
	}
	if (at < 0 || (size_t)at >= total) {
		if (cam_frame_state == 2) {
			cam_frame_state = 3;
		}
		return 0;
	}
	if ((size_t)at < sizeof(cam_frame_head)) {
		from = (caddr_t)&cam_frame_head + at;
		n = sizeof(cam_frame_head) - (size_t)at;
	} else {
		from = (caddr_t)(cam_export ? cam_export : cam_buf) + ((size_t)at - sizeof(cam_frame_head));
		n = total - (size_t)at;
	}
	if (n > (size_t)uio_resid(uio)) {
		n = (size_t)uio_resid(uio);
	}
	if (n > 0x100000) {
		n = 0x100000;
	}
	return uiomove(from, (int)n, uio);
}

static const struct cdevsw cam_frame_cdevsw = {
	.d_open = cam_frame_open, .d_close = cam_frame_close, .d_read = cam_frame_read, .d_write = eno_rdwrt,
	.d_ioctl = eno_ioctl, .d_stop = eno_stop, .d_reset = eno_reset, .d_select = eno_select,
	.d_mmap = eno_mmap, .d_strategy = eno_strat, .d_type = 0
};

extern uint64_t mach_absolute_time(void);

/*
 * src 0: the device reads cam_buf itself (cam8=5, one frame). Otherwise the frame at src is copied into cam_export
 * first (cam8=6: the capture buffers go on being written). False (nothing done) while the export before is unread.
 */
static bool
cam_frame_publish(const char *sensor, uint32_t vts, uint32_t exposure, uint32_t gain, vm_offset_t src)
{
	static uint32_t serial;

	if (cam_frame_state == 2) {
		return false;
	}
	if (src != 0) {
		if (cam_export == 0 &&
		    kmem_alloc(kernel_map, &cam_export, SN_FRAME, KMA_KOBJECT | KMA_DATA, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
			cam_export = 0;
			say("frame: no memory for the export copy\n");
			return false;
		}
		flush_dcache64((addr64_t)src, SN_BYTES, FALSE);         /* the bus wrote it: read from memory */
		memcpy((void *)cam_export, (const void *)src, SN_BYTES);
	} else {
		flush_dcache64((addr64_t)cam_buf, cam_bytes, FALSE);
	}
	bzero(&cam_frame_head, sizeof(cam_frame_head));
	memcpy(cam_frame_head.magic, "CAMFRM01", 8);
	cam_frame_head.head_bytes = sizeof(cam_frame_head);
	cam_frame_head.width = SN_W;
	cam_frame_head.height = SN_H;
	cam_frame_head.stride = SN_LINE;
	cam_frame_head.format = 1;
	cam_frame_head.serial = ++serial;
	cam_frame_head.vts = vts;
	cam_frame_head.exposure = exposure;
	cam_frame_head.gain = gain;
	{
		uint64_t ns;

		absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
		cam_frame_head.ms = ns / NSEC_PER_MSEC;
	}
	strlcpy(cam_frame_head.sensor, sensor, sizeof(cam_frame_head.sensor));
	cam_frame_bytes = SN_BYTES;
	if (cam_frame_major < 0) {
		cam_frame_major = cdevsw_add(-1, &cam_frame_cdevsw);
		if (cam_frame_major < 0 ||
		    devfs_make_node(makedev(cam_frame_major, 0), DEVFS_CHAR, UID_ROOT, GID_WHEEL, 0600, "hakios-camframe") == NULL) {
			say("frame: /dev/hakios-camframe cannot be made\n");
			return false;
		}
	}
	cam_frame_state = 2;
	say("frame: /dev/hakios-camframe has frame %u: %u x %u RAW10 (vts %u exposure %u gain %#x)\n", serial, SN_W, SN_H, vts,
	    exposure, gain);
	return true;
}

/* ---- stage 6: streaming (two buffers in turn), an exposure loop, a frame for the computer now and then ---- */
/*
 * cam8=6 (11-12 23:55). The write master takes the next address from its FIFO at each frame start; "last consumed
 * address" (WM addr status 0) changing to the other buffer = the frame before is complete in the first one, which is
 * then queued again (address + the CSID's RUP / AUP) for the frame after next -- a whole frame time to read it.
 * Exposure loop every 2nd frame: the mean of a 64 x 48 grid of high bytes (black level 16 off) steered to cam8_target
 * (default 45 of 239) by exposure lines (up to VTS - 20), then analog gain (0x100 = 1x .. 0x3fc0, Android's dark-scene
 * value), then a longer frame (VTS 5000 -> 15000, HyperOS's dark-scene VTS), in the sensor's group-hold order. A frame is
 * copied for /dev/hakios-camframe every cam8_every s (default 10) while the one before has been read. cam8_secs (default
 * 30) of streaming; one line a second: frames, fps, exposure, gain, VTS, mean, overflows.
 */
struct ae_state {
	uint32_t vts, exposure, gain;           /* lines, lines, 0x100 = 1x */
};

static bool
ae_write(const struct sensor *s, const struct ae_state *a)
{
	uint8_t vts[2] = { (uint8_t)(a->vts >> 8), (uint8_t)a->vts };

	if (cur->ae == AE_SC) {
		/*
		 * as HyperOS each frame: 0x3800 = 0, VTS, exposure, gain, 0x3800 = 0x10 then 0x60. The exposure is in
		 * whole lines (11-24: HyperOS's 0x1ee0 = 7904 = VTS - 36; written x16 until then, every "line" of AE's was 16 of
		 * the sensor's: 80 us, and the frame rate fell to 1-5 a second as AE moved -- the blinking back camera).
		 */
		uint8_t g0 = 0x00, g1 = 0x10, g2 = 0x60;
		uint32_t e = a->exposure;
		uint8_t et[3] = { (uint8_t)((e >> 16) & 0xf), (uint8_t)(e >> 8), (uint8_t)e };
		uint8_t gain[2] = { (uint8_t)(a->gain >> 8), (uint8_t)a->gain };

		return i2c_burst(s->address, 0x3800, &g0, 1) && i2c_burst(s->address, 0x320e, vts, 2) &&
		       i2c_burst(s->address, 0x3e00, et, 3) && i2c_burst(s->address, 0x3e08, gain, 2) &&
		       i2c_burst(s->address, 0x3800, &g1, 1) && i2c_burst(s->address, 0x3800, &g2, 1);
	}
	if (cur->ae == AE_SMIA) {
		/* 0x0104 = 0x0101 (hold), frame lines, coarse time, analog gain, 0x0104 = 0x0001 (as HyperOS's 16-bit writes) */
		uint8_t hold[2] = { 0x01, 0x01 }, go[2] = { 0x00, 0x01 };
		uint8_t et[2] = { (uint8_t)(a->exposure >> 8), (uint8_t)a->exposure };
		uint8_t gain[2] = { (uint8_t)(a->gain >> 8), (uint8_t)a->gain };

		return i2c_burst(s->address, 0x0104, hold, 2) && i2c_burst(s->address, 0x0340, vts, 2) &&
		       i2c_burst(s->address, 0x0202, et, 2) && i2c_burst(s->address, 0x0204, gain, 2) &&
		       i2c_burst(s->address, 0x0104, go, 2);
	}
	{
		uint8_t hold = 0x01, l1 = 0x11, l2 = 0xa1;
		uint8_t et[3] = { (uint8_t)(a->exposure >> 16), (uint8_t)(a->exposure >> 8), (uint8_t)a->exposure };
		uint8_t gain[5] = { (uint8_t)(a->gain >> 8), (uint8_t)a->gain, 0x01, 0x00, 0x00 };

		return i2c_burst(s->address, 0x3208, &hold, 1) && i2c_burst(s->address, 0x380e, vts, 2) &&
		       i2c_burst(s->address, 0x3500, et, 3) && i2c_burst(s->address, 0x3508, gain, 5) &&
		       i2c_burst(s->address, 0x3208, &l1, 1) && i2c_burst(s->address, 0x3208, &l2, 1);
	}
}

/* the mean brightness of a frame (0-239 above black), from a 64 x 48 grid of high bytes read from memory */
static uint32_t
frame_mean(vm_offset_t buf)
{
	uint32_t sum = 0;

	for (uint32_t gy = 0; gy < 48; gy++) {
		vm_offset_t row = buf + (gy * (SN_H / 48) + SN_H / 96) * SN_LINE;

		for (uint32_t gx = 0; gx < 64; gx++) {
			vm_offset_t p = row + (gx * (SN_W / 64) + SN_W / 128) / 4u * 5u;
			uint8_t v;

			flush_dcache64((addr64_t)p, 64, FALSE);         /* the line from memory, not a stale cached copy */
			v = *(volatile uint8_t *)p;
			sum += v > 16 ? v - 16 : 0;
		}
	}
	return sum / (64u * 48u);
}

static void
ae_step(struct ae_state *a, uint32_t mean, uint32_t target)
{
	uint64_t total = (uint64_t)a->exposure * a->gain;       /* lines x gain (x256) */
	uint64_t want;
	uint32_t ratio = mean ? (target * 256u) / mean : 4u * 256u;

	if (ratio > 4u * 256u) {
		ratio = 4u * 256u;              /* at most x4, at least / 4 a step */
	} else if (ratio < 64u) {
		ratio = 64u;
	}
	want = total * ratio / 256u;
	a->vts = cur->vts;
	a->gain = cur->gain_unity;
	a->exposure = (uint32_t)(want / cur->gain_unity);
	if (a->exposure > a->vts - cur->margin) {
		a->exposure = a->vts - cur->margin;
		a->gain = (uint32_t)(want / a->exposure);
		if (a->gain > cur->gain_max) {
			a->gain = cur->gain_max;
			a->exposure = (uint32_t)(want / a->gain);
			if (a->exposure > cur->vts_max - cur->margin) {
				a->exposure = cur->vts_max - cur->margin;
			}
			if (a->exposure + cur->margin > a->vts) {
				a->vts = a->exposure + cur->margin;
			}
		}
	}
	if (a->exposure < 8) {
		a->exposure = 8;
	}
}

static void
wm_queue(uint32_t addr_shifted)
{
	vm_offset_t wm = lite + IFE_WM0;

	wr(wm + WM_IMAGE_ADDR, addr_shifted);
	wr(wm + WM_ADDR_CFG, 0);
	wr(lite + CSID_RUP_CMD, 0x100);
	wr(lite + CSID_AUP_CMD, 0x100);
	wr(lite + CSID_RUP_AUP_CMD, 1);
}

/* ---- stage 7: /dev/hakios-camera for iOS (userland/src/hakios.camera.h's interface) ---- */
/*
 * cam8=7 (11-13 00:15). The device the iOS side was written for (userland: camera_device.c in mediaserverd through
 * inject_media.c, which turns the capture stack on as soon as the node exists; camera_test). Interface copied from
 * userland/src/hakios.camera.h (keep the two the same):
 *   open    the first starts the stream (the sensor up, the path armed); the last close stops it (sensor down)
 *   read    waits at most 1 s (EAGAIN) for a frame: a header-sized read gets the newest frame's header (its size, its
 *           sensor), a whole read (header + stride x height) the newest frame not read yet; EIO after a stall
 *   write   struct hakios_camera_command: EXPOSURE (lines, gain, frame lines: userland's exposure loop from then on),
 *           KEEP (a picture for the host: to /dev/hakios-camframe, as cam8=5/6's frames), SENSOR (only the number the
 *           frames carry changes: the front OV50M is the one sensor that works yet, and stands in for the back camera
 *           too), FOCUS (kept, no lens motor driven yet)
 * Four capture buffers (60 MB from IOVA 0x3c000000) in turn: one in the hardware, the newest ready one, one being
 * copied to a reader, one free to queue next -- the reader never stalls the capture.
 */
/*
 * (12377) The interface is <sys/board/camera.h> (include/board/camera.h): the same 120-byte header, whose old
 * reserved[5] now carries chip[12], upside_down, darwin_back and darwin_front.
 */
#define NBUF            4
enum { B_FREE, B_HW, B_READY, B_HELD };

static lck_grp_t *cam_lck_grp;
static lck_mtx_t *cam_mtx;
static int cam_dev_major = -1;
static volatile bool cam_want, cam_fault;
static uint32_t buf_state[NBUF];
static int ready_idx = -1;
static uint64_t ready_seq, reader_seq;
static struct hakios_camera_frame buf_meta[NBUF];
static volatile int cam_link_want = -1; /* SENSOR's camera (links[] index; -1: none asked for yet) */
static uint32_t first_link;             /* boot-arg cam8_cam */

/* hakios.camera.h's sensor numbers -> links[]: 1 wide, 2 front, 3 ultra-wide, 4 tele; 0 (macro) -> the tele too */
static int
link_of_ios(uint32_t which)
{
	for (unsigned i = 0; i < NLINKS; i++) {
		if (links[i].ios == which) {
			return (int)i;
		}
	}
	return which == 0 ? 3 : -1;
}
static uint32_t cam_focus = HAKIOS_CAMERA_NO_FOCUS;
static uint32_t lens_at = HAKIOS_CAMERA_NO_FOCUS;       /* the lens motor's position last written (0 .. 1023; lens_start) */
static struct { bool pending; uint32_t lines, gain, frame_lines; } cam_cmd_exposure;
static bool cam_user_ae;

static vm_offset_t
buf_va(int i)
{
	return cam_buf + (vm_offset_t)i * SN_FRAME;
}

static uint32_t
buf_iova8(int i)
{
	return (uint32_t)((CAM_IOVA + (uint64_t)i * SN_FRAME) >> 8);
}

static int
cam_dev_open(__unused dev_t dev, __unused int flags, __unused int type, __unused struct proc *p)
{
	lck_mtx_lock(cam_mtx);
	if (!cam_want) {
		cam_want = true;
		cam_fault = false;
		wakeup(&cam_want);
		say("ios: /dev/hakios-camera opened: the stream starts\n");
	}
	lck_mtx_unlock(cam_mtx);
	return 0;
}

/* (a character device's close comes once, at the last close) */
static int
cam_dev_close(__unused dev_t dev, __unused int flags, __unused int type, __unused struct proc *p)
{
	lck_mtx_lock(cam_mtx);
	cam_want = false;
	cam_user_ae = false;
	wakeup(&cam_want);
	wakeup(&ready_seq);
	lck_mtx_unlock(cam_mtx);
	say("ios: /dev/hakios-camera closed: the stream stops\n");
	return 0;
}

static int
cam_dev_read(__unused dev_t dev, struct uio *uio, __unused int ioflag)
{
	bool header_only = (size_t)uio_resid(uio) <= sizeof(struct hakios_camera_frame);
	struct hakios_camera_frame head;
	struct timespec ts = { 1, 0 };
	int i, error = 0;

	lck_mtx_lock(cam_mtx);
	while (!cam_fault && (ready_idx < 0 || (!header_only && ready_seq == reader_seq))) {
		if (msleep(&ready_seq, cam_mtx, PCATCH, "hakcam", &ts) != 0) {
			break;
		}
	}
	if (cam_fault) {
		lck_mtx_unlock(cam_mtx);
		return EIO;
	}
	if (ready_idx < 0 || (!header_only && ready_seq == reader_seq)) {
		lck_mtx_unlock(cam_mtx);
		return EAGAIN;
	}
	i = ready_idx;
	head = buf_meta[i];
	head.focus = lens_at != HAKIOS_CAMERA_NO_FOCUS ? cam_focus : HAKIOS_CAMERA_NO_FOCUS;   /* no motor: no search */
	if (!header_only) {
		buf_state[i] = B_HELD;
		reader_seq = ready_seq;
	}
	lck_mtx_unlock(cam_mtx);
	{
		size_t want = (size_t)uio_resid(uio);

		error = uiomove((caddr_t)&head, (int)(want < sizeof(head) ? want : sizeof(head)), uio);
	}
	if (!header_only && error == 0) {
		size_t want = (size_t)uio_resid(uio);

		size_t bytes = (size_t)head.stride * head.height;

		flush_dcache64((addr64_t)buf_va(i), (unsigned)bytes, FALSE);  /* the bus wrote it: read it from memory */
		error = uiomove((caddr_t)buf_va(i), (int)(want < bytes ? want : bytes), uio);
	}
	if (!header_only) {
		lck_mtx_lock(cam_mtx);
		buf_state[i] = ready_idx == i ? B_READY : B_FREE;
		lck_mtx_unlock(cam_mtx);
	}
	return error;
}

static int
cam_dev_write(__unused dev_t dev, struct uio *uio, __unused int ioflag)
{
	struct hakios_camera_command c;
	int error;

	if ((size_t)uio_resid(uio) < sizeof(c)) {
		return EINVAL;
	}
	if ((error = uiomove((caddr_t)&c, sizeof(c), uio)) != 0) {
		return error;
	}
	switch (c.command) {
	case HAKIOS_CAMERA_EXPOSURE:
		lck_mtx_lock(cam_mtx);
		cam_cmd_exposure.lines = c.a;
		cam_cmd_exposure.gain = c.b;
		cam_cmd_exposure.frame_lines = c.c;
		cam_cmd_exposure.pending = true;
		if (!cam_user_ae) {
			cam_user_ae = true;
			say("ios: exposure from userland from now on (%u lines, gain %#x, frame %u)\n", c.a, c.b, c.c);
		}
		lck_mtx_unlock(cam_mtx);
		break;
	case HAKIOS_CAMERA_SENSOR: {
		int l = link_of_ios(c.a);

		if (l < 0) {
			say("ios: camera %u asked for: no such camera\n", c.a);
			return ENODEV;
		}
		lck_mtx_lock(cam_mtx);
		if (l != cam_link_want) {
			say("ios: camera %u asked for: the %s\n", c.a, links[l].name);
			cam_link_want = l;
			cam_user_ae = false;            /* its exposure numbers are another sensor's */
			cam_cmd_exposure.pending = false;
			wakeup(&cam_want);
		}
		lck_mtx_unlock(cam_mtx);
		break;
	}
	case HAKIOS_CAMERA_FOCUS:
		cam_focus = c.a > 1023 ? 1023 : c.a;
		break;
	case HAKIOS_CAMERA_KEEP:
		/* a picture for the host (a width, b height, c stride, d format): to /dev/hakios-camframe */
		if (c.bytes > SN_FRAME || cam_frame_state == 2) {
			uio_setresid(uio, 0);
			break;
		}
		if (cam_export == 0 &&
		    kmem_alloc(kernel_map, &cam_export, SN_FRAME, KMA_KOBJECT | KMA_DATA, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
			cam_export = 0;
			uio_setresid(uio, 0);
			break;
		}
		if ((error = uiomove((caddr_t)cam_export, (int)c.bytes, uio)) == 0) {
			bzero(&cam_frame_head, sizeof(cam_frame_head));
			memcpy(cam_frame_head.magic, "CAMFRM01", 8);
			cam_frame_head.head_bytes = sizeof(cam_frame_head);
			cam_frame_head.width = c.a;
			cam_frame_head.height = c.b;
			cam_frame_head.stride = c.c;
			cam_frame_head.format = c.d;
			strlcpy(cam_frame_head.sensor, "kept by userland", sizeof(cam_frame_head.sensor));
			cam_frame_bytes = c.bytes;
			if (cam_frame_major >= 0) {
				cam_frame_state = 2;
			}
			say("ios: a picture kept for the host: %ux%u stride %u format %u, %u bytes\n", c.a, c.b, c.c, c.d, c.bytes);
		}
		return error;
	default:
		break;
	}
	uio_setresid(uio, 0);
	return 0;
}

static const struct cdevsw cam_dev_cdevsw = {
	.d_open = cam_dev_open, .d_close = cam_dev_close, .d_read = cam_dev_read, .d_write = cam_dev_write,
	.d_ioctl = eno_ioctl, .d_stop = eno_stop, .d_reset = eno_reset, .d_select = eno_select,
	.d_mmap = eno_mmap, .d_strategy = eno_strat, .d_type = 0
};

static bool cam_node_made;

/*
 * The devices registered once, their nodes made; a node that cannot be made yet (devfs not up this early in the boot) is
 * tried again every 500 ms for up to 30 s.
 */
static bool
cam_dev_make(void)
{
	if (cam_mtx == NULL) {
		cam_lck_grp = lck_grp_alloc_init("hakios.cam8", LCK_GRP_ATTR_NULL);
		cam_mtx = lck_mtx_alloc_init(cam_lck_grp, LCK_ATTR_NULL);
	}
	if (cam_frame_major < 0) {
		cam_frame_major = cdevsw_add(-1, &cam_frame_cdevsw);
	}
	if (cam_dev_major < 0) {
		cam_dev_major = cdevsw_add(-1, &cam_dev_cdevsw);
	}
	if (cam_dev_major < 0) {
		say("ios: /dev/hakios-camera: no device number\n");
		return false;
	}
	for (int tries = 0; !cam_node_made && tries < 60; tries++) {
		if (devfs_make_node(makedev(cam_dev_major, 0), DEVFS_CHAR, UID_ROOT, GID_WHEEL, 0666, "hakios-camera") != NULL) {
			cam_node_made = true;
			if (cam_frame_major >= 0) {     /* the camframe node too, so that KEEP has somewhere to go */
				(void)devfs_make_node(makedev(cam_frame_major, 0), DEVFS_CHAR, UID_ROOT, GID_WHEEL, 0600, "hakios-camframe");
			}
			say("ios: /dev/hakios-camera made (major %d, try %d): iOS's capture stack can open it\n", cam_dev_major, tries + 1);
		} else {
			ms(500);
		}
	}
	if (!cam_node_made) {
		say("ios: /dev/hakios-camera cannot be made\n");
	}
	return cam_node_made;
}

/*
 * The lens motor (11-13 10:40). Only the wide's so far: its VCM on the wide's own bus (CCI0 master 1, gpio111 / 112),
 * 7-bit address 0x0c, supply = the wide's VAF (gpio160, on with the sensor). From HyperOS's CCI trace
 * (work/cam-scripts/ccipkt1.py back/cam-kmsg.txt 1 0xc): 1-byte registers; 0x02 = 0x00 wakes it (0x40 = standby),
 * 0x00 takes the position as 12 bits in the top of 2 bytes (0x1dd0 = 477). HyperOS parks it at 0x7e0 (2016, the middle:
 * a two-way motor at rest) and focused a room at 1300-1500 (of 323 .. 2000 seen while streaming). Userland's
 * HAKIOS_CAMERA_FOCUS 0 (far) .. 1023 maps to code LENS_BASE + 3 x position (its search, 16 .. 768, = 304 .. 2560).
 * A cam8_lens boot-arg of 0 leaves the motor alone (no focus in the frames: userland does not search).
 */
#define LENS_BASE               256u
#define LENS_PARK               2016u
#define LENS_START              350u            /* = code 1306, where HyperOS focused a room */

static uint8_t
lens_address(void)
{
	uint32_t on = 1;

	(void)PE_parse_boot_argn("cam8_lens", &on, sizeof(on));
	return on && cur == &links[2] ? 0x0c : 0;
}

static bool
lens_reg(uint8_t reg, const uint8_t *data, unsigned n)
{
	bool ok;

	i2c_start();
	ok = i2c_write((uint8_t)(lens_address() << 1)) && i2c_write(reg);
	for (unsigned i = 0; ok && i < n; i++) {
		ok = i2c_write(data[i]);
	}
	i2c_stop();
	return ok;
}

static bool
lens_code(uint32_t code)
{
	uint8_t v[2];

	code = code > 4095 ? 4095 : code;
	v[0] = (uint8_t)(code >> 4);
	v[1] = (uint8_t)(code << 4);
	return lens_reg(0x00, v, 2);
}

/* the lens woken and walked (steps of 100 codes, 2 ms apart: no knock) from its rest to `pos' */
static void
lens_start(uint32_t pos)
{
	uint8_t wake = 0x00;
	uint32_t to = LENS_BASE + 3 * pos, code = LENS_PARK;

	lens_at = HAKIOS_CAMERA_NO_FOCUS;
	if (lens_address() == 0) {
		return;
	}
	/*
	 * Run cam8d3 (11:45): a bus scan here found 0x0c answering (and 0x10 the sensor, 0x51 / 0x59) -- but the scan took
	 * over a second inside the stream's start: "stalled", fault, iOS dropped the camera. NEVER anything slow here.
	 * So the address is right and a later byte is refused: three tries, 5 ms apart, and which byte failed is said.
	 */
	{
		int stage = -1;

		for (int t = 0; t < 3 && stage != 0; t++) {
			if (t) {
				ms(5);
			}
			i2c_start();
			stage = !i2c_write((uint8_t)(lens_address() << 1)) ? 1 : !i2c_write(0x02) ? 2 : !i2c_write(wake) ? 3 : 0;
			i2c_stop();
		}
		/* run cam8d4 (11:52): woken, then the position at once was refused; HyperOS waits 3.2 ms between the two */
		ms(5);
		if (stage != 0 || !lens_code(code)) {
			say("lens: the motor at 0x%02x refuses %s: no focus\n", lens_address(),
			    stage == 1 ? "its address" : stage == 2 ? "register 0x02" : stage == 3 ? "the wake byte" :
			    "the position (register 0x00)");
			return;
		}
	}
	while (code != to) {
		code = code > to ? (code - to > 100 ? code - 100 : to) : (to - code > 100 ? code + 100 : to);
		(void)lens_code(code);
		ms(2);
	}
	lens_at = pos;
	say("lens: motor 0x%02x awake, at %u (code %u)\n", lens_address(), pos, to);
}

static void
lens_stop(void)
{
	uint8_t standby = 0x40;
	uint32_t code;

	if (lens_at == HAKIOS_CAMERA_NO_FOCUS) {
		return;
	}
	for (code = LENS_BASE + 3 * lens_at; code != LENS_PARK;) {
		code = code > LENS_PARK ? (code - LENS_PARK > 100 ? code - 100 : LENS_PARK) :
		    (LENS_PARK - code > 100 ? code + 100 : LENS_PARK);
		(void)lens_code(code);
		ms(2);
	}
	(void)lens_reg(0x02, &standby, 1);
	lens_at = HAKIOS_CAMERA_NO_FOCUS;
	say("lens: parked, standby\n");
}

/*
 * The stream (cam8=6: cam8_secs seconds; cam8=7: while /dev/hakios-camera is open). NBUF buffers in turn (cam8=6: 2):
 * the write master's "last consumed address" moving on = the buffer before holds a whole frame: it becomes the ready
 * one (the ready one before it is freed unless a reader holds it), and a free buffer is queued for the frame after next.
 */
static void
sensor_stream(const struct sensor *s)
{
	vm_offset_t wm = lite + IFE_WM0;
	const int nbuf = level >= 7 ? NBUF : 2;
	uint32_t secs = 30, every = level >= 7 ? 0 : 10, target = 45, frames = 0, frames_sec = 0, ovf = 0, mean = 0;
	uint64_t t0 = mach_absolute_time(), tick, next_sec, next_export, last_change, last_done = 0, interval_sum = 0;
	struct ae_state ae = { cur->vts, cur->exp, cur->gain };  /* the table's own starting values */
	int writing = -1;
	uint32_t line_ns = 33333333u / cur->vts, intervals = 0;  /* 30 fps until measured */

	(void)PE_parse_boot_argn("cam8_secs", &secs, sizeof(secs));
	(void)PE_parse_boot_argn("cam8_every", &every, sizeof(every));
	(void)PE_parse_boot_argn("cam8_target", &target, sizeof(target));
	nanoseconds_to_absolutetime(NSEC_PER_SEC, &tick);      /* one second in timer ticks (19.2 MHz here, not 24) */
	next_sec = t0 + tick;
	next_export = t0 + tick * 2;
	last_change = t0;
	if (cam_mtx != NULL) {
		lck_mtx_lock(cam_mtx);
	}
	for (int i = 0; i < NBUF; i++) {
		buf_state[i] = B_FREE;
	}
	buf_state[0] = buf_state[1] = B_HW;     /* buffer 0 was queued when the path was armed */
	ready_idx = -1;
	if (cam_mtx != NULL) {
		lck_mtx_unlock(cam_mtx);
	}
	wm_queue(buf_iova8(1));
	/* the lens was woken in sensor_run before stream on (run cam8d5, 12:05: woken here it cost the two queued buffers) */
	cam_focus = lens_at;
	say("stream: %s, %d buffers, a frame for the computer every %u s, exposure target %u\n",
	    level >= 7 ? "while /dev/hakios-camera is open" : "a fixed time", nbuf, every, target);
	for (;;) {
		uint32_t consumed = rd(wm + WM_ADDR_STATUS_0), now_ovf = rd(lite + IFE_BUS + IFE_BUS_OVERFLOW);
		uint64_t now = mach_absolute_time();
		int c = -1;

		if (level >= 7 ? !cam_want || (cam_link_want >= 0 && &links[cam_link_want] != cur) : now - t0 >= secs * tick) {
			break;
		}
		if (now_ovf) {
			ovf++;
			wr(lite + IFE_BUS + 0x60, now_ovf);     /* overflow_status_clear */
		}
		for (int i = 0; i < nbuf; i++) {
			if (consumed == buf_iova8(i)) {
				c = i;
			}
		}
		if (c >= 0 && c != writing) {
			if (writing >= 0) {
				int done = writing, next = -1;

				frames++;
				frames_sec++;
				if (frames == 1) {
					say("timing: %s: FIRST FRAME +%llu ms\n", cur->name, run_ms());
				}
				if (last_done) {
					uint64_t ns;

					absolutetime_to_nanoseconds(now - last_done, &ns);
					interval_sum += ns;
					if (++intervals == 8) {
						/* a line's time from the frames' own spacing: (frame time) / (frame lines) */
						line_ns = (uint32_t)(interval_sum / 8 / ae.vts);
						interval_sum = 0;
						intervals = 0;
					}
				}
				last_done = now;
				if (cam_mtx != NULL) {
					lck_mtx_lock(cam_mtx);
				}
				if (ready_idx >= 0 && buf_state[ready_idx] == B_READY) {
					buf_state[ready_idx] = B_FREE;
				}
				buf_state[done] = B_READY;
				ready_idx = done;
				ready_seq++;
				{
					struct hakios_camera_frame *m = &buf_meta[done];

					bzero(m, sizeof(*m));
					memcpy(m->magic, HAKIOS_CAMERA_MAGIC, 8);
					m->header_bytes = sizeof(*m);
					m->width = SN_W;
					m->height = SN_H;
					m->stride = SN_LINE;
					m->format = 1;
					m->bayer = cur->bayer;  /* the front: RGGB (11-12 23:49, the first colour picture) */
					m->black = 64;
					m->sequence = ready_seq;
					m->time = now;
					m->exposure_lines = ae.exposure;
					m->line_ns = line_ns;
					m->gain = ae.gain;
					m->gain_unity = cur->gain_unity;
					m->gain_max = cur->gain_max;
					m->frame_lines = ae.vts;
					m->frame_lines_min = cur->vts;
					m->frame_lines_max = cur->vts_max;
					m->margin = cur->margin;
					m->sensor = cur->ios;
					strlcpy(m->chip, cur->chip, sizeof(m->chip));  /* (12377) */
					m->upside_down = cur->upside_down;
					m->darwin_back = DARWIN_BACK;
					m->darwin_front = DARWIN_FRONT;
				}
				for (int i = 0; i < nbuf && next < 0; i++) {
					if (buf_state[i] == B_FREE) {
						next = i;
					}
				}
				if (next < 0) {
					next = done;            /* (cannot happen with 4: one in the hardware, ready, held, free) */
				}
				buf_state[next] = B_HW;
				if (cam_mtx != NULL) {
					wakeup(&ready_seq);
					lck_mtx_unlock(cam_mtx);
				}
				wm_queue(buf_iova8(next));
				/* the lens to userland's position (its search moves it 48 at most a time: 144 codes) */
				{
					uint32_t want = cam_focus;

					if (lens_at != HAKIOS_CAMERA_NO_FOCUS && want != HAKIOS_CAMERA_NO_FOCUS && want != lens_at) {
						if (!lens_code(LENS_BASE + 3 * want)) {
							say("lens: position %u NOT acknowledged\n", want);
						}
						lens_at = want;
					}
				}
				/* exposure: userland's when it has given one, else ours every 2nd frame */
				if (cam_mtx != NULL && cam_cmd_exposure.pending) {
					lck_mtx_lock(cam_mtx);
					ae.vts = cam_cmd_exposure.frame_lines;
					ae.exposure = cam_cmd_exposure.lines;
					ae.gain = cam_cmd_exposure.gain;
					cam_cmd_exposure.pending = false;
					lck_mtx_unlock(cam_mtx);
					if (ae.gain < cur->gain_unity) {
						ae.gain = cur->gain_unity;
					} else if (ae.gain > cur->gain_max) {
						ae.gain = cur->gain_max;
					}
					if (ae.vts < cur->vts || ae.vts < ae.exposure + cur->margin) {
						ae.vts = ae.exposure + cur->margin > cur->vts ? ae.exposure + cur->margin : cur->vts;
					}
					if (ae.vts > cur->vts_max) {
						ae.vts = cur->vts_max;
					}
					if (ae.exposure > ae.vts - cur->margin) {
						ae.exposure = ae.vts - cur->margin;
					}
					if (ae.exposure < 8) {
						ae.exposure = 8;
					}
					(void)ae_write(s, &ae);
				} else if (!cam_user_ae && frames % 2 == 0) {
					mean = frame_mean(buf_va(done));
					ae_step(&ae, mean, target);
					if (!ae_write(s, &ae)) {
						say("stream: exposure write NOT acknowledged\n");
					}
				}
				if (every && now >= next_export &&
				    cam_frame_publish(cur->name, ae.vts, ae.exposure, ae.gain, buf_va(done))) {
					next_export = now + every * tick;
				}
			}
			writing = c;
			last_change = now;
		}
		if (now - last_change > tick) {
			say("stream: no new frame for 1 s (frames %u) -- stalled\n", frames);
			path_status("stall");
			csiphy_status("stall");
			if (cam_mtx != NULL) {
				lck_mtx_lock(cam_mtx);
				cam_fault = true;
				wakeup(&ready_seq);
				lck_mtx_unlock(cam_mtx);
			}
			break;
		}
		if (now >= next_sec) {
			say("stream: %u frames (%u/s), exposure %u gain %#x vts %u (%s), mean %u, line %u ns, overflows %u\n", frames,
			    frames_sec, ae.exposure, ae.gain, ae.vts, cam_user_ae ? "userland's" : "ours", mean, line_ns, ovf);
			frames_sec = 0;
			next_sec += tick;
		}
		us(300);
	}
	lens_stop();
	say("stream: end -- %u frames, %u overflows\n", frames, ovf);
}

static void
sensor_run(void)
{
	const struct sensor *s = cur->s;
	vm_offset_t rdi = lite + CSID_RDI0, wm = lite + IFE_WM0;
	uint32_t frame_incr = (SN_FRAME + 4095u) & ~4095u;
	int on;
	uint8_t one = 1, zero = 0;

	run_began = mach_absolute_time();
	say("==== the %s: CSIPHY %u %s, %u x %u ====\n", cur->name, cur->phy, cur->cphy ? "C-PHY 3 trios" : "D-PHY 4 lanes",
	    SN_W, SN_H);
	cpas_qchannels();
	if (!csiphy_on()) {
		say("sensor: CSIPHY %u not up: no run\n", cur->phy);
		return;
	}
	/* the camera's NoC port to memory (run 1: write master overflow, nothing written) */
	(void)bcm_vote("MM1", 1000000, 2000000);
	/*
	 * Run 9b (23:16): the write master stalled 92 % into the frame (run 8's frame had completed): memory bandwidth at
	 * whatever the boot loader's display vote left. MM0 (mnoc hf -> mem noc), SH0 (llcc), MC0 (DDR) voted generously --
	 * from our slot a vote REPLACES the display's, so only ever far above what it needs (6 GB/s avg, 8 GB/s peak), and
	 * never voted down (cam8_bw=0: not voted).
	 */
	{
		uint32_t bw = 1;

		(void)PE_parse_boot_argn("cam8_bw", &bw, sizeof(bw));
		if (bw) {
			(void)bcm_vote_node("MM0", 6000000, 8000000, 64);
			(void)bcm_vote_node("SH0", 6000000, 8000000, 64);
			(void)bcm_vote_node("MC0", 6000000, 8000000, 16);
		}
	}
	{
		/* run 5 (22:42) with both this and the RCG bit-20 change: the whole phone reset (HyperOS came up, no log) */
		uint32_t noc = 1;       /* run 11 (23:29): safe once camnoc_nrt_axi runs, and its QoS cured the overflow */

		(void)PE_parse_boot_argn("cam8_noc", &noc, sizeof(noc));
		if (noc) {
			camnoc_rt_on();
		}
	}
	/*
	 * CSID-lite 0: reset, receiver on the link's PHY (phy_sel = PHY + base index 1), D-PHY 4 lanes 0x3210 or C-PHY
	 * (phy_type 1) 3 trios 0x210, as path_run otherwise
	 */
	wr(lite + CSID_TOP_IRQ_CLEAR, 0xffffffff);
	wr(lite + CSID_RX_IRQ_CLEAR, 0xfffffff);
	wr(lite + CSID_RDI0_IRQ_CLEAR, 0x7fff);
	wr(lite + CSID_IRQ_CMD, 1);
	wr(lite + CSID_TOP_IRQ_MASK, 1);
	wr(lite + CSID_RESET_CFG, 1u << 4 | 1u);
	wr(lite + CSID_RESET_CMD, 1);
	for (int i = 0; i < 100 && !(rd(lite + CSID_TOP_IRQ_STATUS) & 1); i++) {
		us(10);
	}
	wr(lite + CSID_TOP_IRQ_CLEAR, 0xffffffff);
	wr(lite + CSID_IRQ_CMD, 1);
	wr(lite + CSID_TOP_IRQ_MASK, 0xffffffff);
	wr(lite + CSID_RX_IRQ_MASK, 0xfffffff);
	wr(lite + CSID_RDI0_IRQ_MASK, 0x7fff);
	wr(lite + CSID_RX_CFG0, (uint32_t)cur->lane_cfg << 4 | (cur->lanes - 1u) | (uint32_t)cur->cphy << 24 |
	    (cur->phy + 1u) << 20);
	{
		/*
		 * 11-13 tele: rx irq 0x10007077 = UNMAPPED_VC_DT, RDI0 takes nothing. cam8_vc / cam8_dt choose RDI0's VC / DT
		 * (default 0 / 0x2b RAW10); the capture registers latch only packets of that VC / DT (long + C-PHY header).
		 */
		/* run cam8c1 (11-13 10:00): the tele's only full-width RAW10 lines (WC 5120) are unmapped on VC 4 */
		/*
		 * run cam8c3 (10:19, VC 4 + full width + EPD): VC 4 is a 576-line stream (camif0 0x2400000; the wide's image
		 * reads 0x9001400 = 2304 x 5120) -> WM size violation: the 2PD data. The image is VC 0, which the CSID tells
		 * from VC 4 only in full-width VC mode (before it, "VC 0 DT 0x2b" matched nothing). cam8_vcx: full width.
		 */
		uint32_t vc = 0, dt = TP_DT, vcx = cur == &links[3] ? 1 : 0;
		/*
		 * run cam8c2 (10:10): on VC 4 the tele's RDI0 gets SOF / lines but never EOF; rx 0x7077 = DL0-2_EOT_LOST and the
		 * receiver freezes at 115360 packets. RX_CFG1 as cam_ife_csid_ver2 builds it: bit 2 vc_mode (VC full width,
		 * set whenever a VC > 3), bit 8 EPD (C-PHY extended packet delimiter: packets without EOT between them; the
		 * HAL's per-stream flag). cam8_epd: 0 off, 1 on (default on for the tele only).
		 */
		uint32_t epd = cur == &links[3] ? 1 : 0;

		(void)PE_parse_boot_argn("cam8_vc", &vc, sizeof(vc));
		(void)PE_parse_boot_argn("cam8_dt", &dt, sizeof(dt));
		(void)PE_parse_boot_argn("cam8_epd", &epd, sizeof(epd));
		(void)PE_parse_boot_argn("cam8_vcx", &vcx, sizeof(vcx));
		vc &= 0x1f;
		dt &= 0x3f;
		if (vc > 3) {
			vcx = 1;
		}
		wr(lite + CSID_RX_CFG1, 1u << 0 | 1u << 6 | 1u << 13 | (vcx ? 1u << 2 : 0) | (epd ? 1u << 8 : 0));
		say("sensor: RDI0 takes VC %u DT %#x; rx cfg1 %#x (VC full width %s, EPD %s)\n", vc, dt, rd(lite + CSID_RX_CFG1),
		    vcx ? "on" : "off", epd ? "on" : "off");
		wr(lite + CSID_RX_CAPTURE_CTRL, 1u << 0 | 1u << 1 | (uint32_t)cur->cphy << 2 | dt << 4 | vc << 10 | vc << 15 |
		    dt << 20 | vc << 26);
		wr(rdi + CSID_PATH_CFG0, vc << 22 | dt << 16 | 0xfu << 12 | 1u << 6 | 2u << 8);
	}
	wr(rdi + CSID_PATH_CFG0, rd(rdi + CSID_PATH_CFG0) | 1u << 31);
	/* IFE-lite 0 write master 0: one whole frame */
	wr(lite + IFE_TOP + IFE_TOP_IRQ_CLEAR0, 0xffffffff);
	wr(lite + IFE_TOP + IFE_TOP_IRQ_CMD, 1);
	wr(lite + IFE_TOP + IFE_TOP_IRQ_MASK0, 0x30000);
	wr(lite + IFE_BUS + IFE_BUS_IRQ_CLEAR0, 0xffffffff);
	wr(lite + IFE_BUS + IFE_BUS_IRQ_CMD, 1);
	wr(lite + IFE_BUS + IFE_BUS_IRQ_MASK0, 0xd0000000u | 1u << 16);
	wr(wm + WM_PACKER_CFG, 0);
	wr(wm + WM_MMU_PREFETCH_CFG, 1);
	wr(wm + WM_MMU_PREFETCH_MAX, 0xffffffff);
	wr(wm + WM_IMAGE_CFG0, SN_H << 16 | ((SN_LINE + 15u) / 16u));
	wr(wm + WM_IMAGE_CFG1, 0);
	wr(wm + WM_IMAGE_CFG2, SN_LINE);
	wr(wm + WM_IRQ_SUBSAMPLE_PERIOD, 0);
	wr(wm + WM_IRQ_SUBSAMPLE_PATTERN, 1);
	wr(wm + WM_IMAGE_ADDR, (uint32_t)(CAM_IOVA >> 8));
	wr(wm + WM_ADDR_CFG, (uint32_t)(CAM_IOVA & 0xff));
	wr(wm + WM_FRAME_INCR, frame_incr >> 8);
	wr(wm + 0x7c, 11u << 8);                                /* debug_status_cfg (start_wm: enable_debug_status_1) */
	wr(lite + IFE_TOP + 0x3dc, 0x3);                        /* top_debug_cfg (resource_start: top_debug_cfg_en) */
	wr(wm + WM_CFG, 1);
	wr(lite + CSID_RUP_CMD, 0x100);
	wr(lite + CSID_AUP_CMD, 0x100);
	wr(lite + CSID_RUP_AUP_CMD, 1);
	wr(rdi + CSID_PATH_CTRL, 1);
	path_status("armed");
	csiphy_status("armed");
	if (cur->cphy && (level < 6 || cam_diag)) {
		csiphy_dump("armed");
	}
	say("timing: %s: path armed +%llu ms\n", cur->name, run_ms());

	/* the sensor: powered up as cam8=2 does, its chip ID read, Android's table, stream on */
	say("---- %s: streaming ----\n", s->name);
	on = sensor_up(s);
	say("timing: %s: powered +%llu ms\n", cur->name, run_ms());
	if (on < 0) {
		say("sensor: not powered\n");
		path_stop();
		return;
	}
	{
		uint16_t id = 0;

		if (read16(s->address, cur->id_reg, &id)) {
			say("sensor: chip ID 0x%04x at 0x%04x (%s)\n", id, cur->id_reg, id == cur->id ? "as expected" : "NOT the expected one");
		} else {
			say("sensor: the %s does not answer at 0x%02x: powered down, no run\n", cur->name, s->address);
			power_down(s, on);
			path_stop();
			return;
		}
	}
	say("timing: %s: chip ID read +%llu ms\n", cur->name, run_ms());
	if (!sensor_table(s->address, cur->table, cur->table_size)) {
		say("sensor: the table did not go through cleanly: streaming anyway, to see what arrives\n");
	}
	/* (12-03) the 4:3 photo mode over the table's 16:9 one, as HyperOS changes modes (camera_sm8850_mode43.h) */
	if (MODE43) {
		say("sensor: the 4:3 mode (4096 x 3072) over the table's\n");
		if (!sensor_table(s->address, cur->t43, cur->t43_size)) {
			say("sensor: the 4:3 mode did not go through cleanly\n");
		}
	}
	say("timing: %s: table written +%llu ms\n", cur->name, run_ms());
	/*
	 * Exposure (run 11, 23:29: the first real picture -- a lit diagonal edge -- was almost all black level): the table
	 * ends with HyperOS's starting AE (VTS 5000, exposure 0x5dc, gain 0x5c8); its second open of the same scene used
	 * VTS 15000, exposure 0x3a88, gain 0x3fc0 -- written here in its own group-hold order (cam8_exp=0: not).
	 */
	{
		uint32_t exp = level == 5 && cur == &links[0];  /* cam8=6: Android's starting values, then the loop */

		(void)PE_parse_boot_argn("cam8_exp", &exp, sizeof(exp));
		if (exp && cur->ae == AE_OV) {
			static const uint8_t hold[] = { 0x01 }, vts[] = { 0x3a, 0x98 }, et[] = { 0x00, 0x3a, 0x88 },
			    gain[] = { 0x3f, 0xc0, 0x01, 0x00, 0x00 }, launch1[] = { 0x11 }, launch2[] = { 0xa1 };
			bool ok = i2c_burst(s->address, 0x3208, hold, 1) && i2c_burst(s->address, 0x380e, vts, 2) &&
			    i2c_burst(s->address, 0x3500, et, 3) && i2c_burst(s->address, 0x3508, gain, 5) &&
			    i2c_burst(s->address, 0x3208, launch1, 1) && i2c_burst(s->address, 0x3208, launch2, 1);

			say("sensor: long exposure (VTS 15000, exposure 0x3a88, gain 0x3fc0) %s\n", ok ? "set" : "NOT SET");
		}
	}
	/*
	 * The lens motor woken and walked to its start BEFORE stream on: once frames flow, only two buffers are queued and
	 * tens of ms of I2C before the stream loop lose them both -> "stalled", fault, iOS drops the camera (12:05).
	 */
	lens_at = HAKIOS_CAMERA_NO_FOCUS;
	if (level >= 6) {
		lens_start(LENS_START);
	}
	say("sensor: stream on %s\n", i2c_burst(s->address, 0x0100, &one, 1) ? "acknowledged" : "NOT ACKNOWLEDGED");
	say("timing: %s: stream on +%llu ms\n", cur->name, run_ms());
	/* (12-03) for iOS (cam8 >= 6) the C-PHY check below costs 300 ms before any frame is handed on: cam8_diag=1 only */
	if (cur->cphy && (level < 6 || cam_diag)) {
		/* does it stream? SMIA's frame_count (0x0005) and mode_select (0x0100) read back 200 / 300 ms in */
		uint16_t fc1 = 0, fc2 = 0, mode = 0;

		ms(200);
		(void)read16(s->address, 0x0004, &fc1);
		ms(100);
		(void)read16(s->address, 0x0004, &fc2);
		(void)read16(s->address, 0x0100, &mode);
		say("sensor: frame count %#x -> %#x in 100 ms, mode_select %#x\n", fc1 & 0xff, fc2 & 0xff, mode >> 8);
		csiphy_status("+300 ms");
		csiphy_dump("+300ms");
	}
	if (level >= 6) {
		sensor_stream(s);
		(void)i2c_burst(s->address, 0x0100, &zero, 1);        /* stream off */
		ms(50);
		path_stop();
		path_status("stopped");
		power_down(s, on);
		return;
	}
	/*
	 * Run 8 (23:04): the first frame landed (whole buffer written, all black level 15: a sensor's first frame) and the
	 * write master stopped after its one address. The same address is queued again every ~150 ms (address, then the
	 * CSID's RUP / AUP for RDI 0), so the buffer ends with a frame from ~0.6-0.8 s after stream on.
	 */
	for (unsigned t = 0; t < 5; t++) {
		ms(150);
		wr(wm + WM_IMAGE_ADDR, (uint32_t)(CAM_IOVA >> 8));
		wr(wm + WM_ADDR_CFG, (uint32_t)(CAM_IOVA & 0xff));
		wr(lite + CSID_RUP_CMD, 0x100);
		wr(lite + CSID_AUP_CMD, 0x100);
		wr(lite + CSID_RUP_AUP_CMD, 1);
		if (t == 0 || t == 4) {
			path_status(t == 0 ? "+150 ms" : "+750 ms");
			csiphy_status(t == 0 ? "+150 ms" : "+750 ms");
		}
	}
	ms(100);
	ife_debug("+850 ms");
	(void)i2c_burst(s->address, 0x0100, &zero, 1);                /* stream off */
	ms(50);
	path_stop();
	path_status("stopped");
	sensor_thumbnail();
	{
		uint32_t exp = 1;

		(void)PE_parse_boot_argn("cam8_exp", &exp, sizeof(exp));
		exp = exp && cur == &links[0];
		(void)cam_frame_publish(cur->name, exp ? 15000 : cur->vts, exp ? 0x3a88 : cur->exp, exp ? 0x3fc0 : cur->gain, 0);
	}
	power_down(s, on);
}

static void
camera_thread(void *arg __unused, wait_result_t w __unused)
{
	uint32_t delay_s = 45, only = 0, keep = 0;

	(void)PE_parse_boot_argn("cam8_delay", &delay_s, sizeof(delay_s));
	(void)PE_parse_boot_argn("cam8_only", &only, sizeof(only));
	(void)PE_parse_boot_argn("cam8_keep", &keep, sizeof(keep));
	/* cam8_cam: the camera of cam8=5 / 6, and of cam8=7 until iOS asks for one (0 front, 1 ultra, 2 wide, 3 tele) */
	(void)PE_parse_boot_argn("cam8_cam", &first_link, sizeof(first_link));
	if (first_link >= NLINKS) {
		first_link = 0;
	}
	/*
	 * cam8=7: the node at once, before the delay (it touches no hardware). 11-13 08:05: made 45 s in, it came after
	 * mediaserverd had started and found no camera ("no camera, so no device vendor"); the device it built later was
	 * asked 5 things and invalidated -- the capture sources are listed when mediaserverd starts. An open before the
	 * hardware is up waits (reads: EAGAIN) until the setup below is done.
	 */
	if (level >= 7) {
		(void)cam_dev_make();
	}
	ms(delay_s * 1000);
	tlmm = ml_io_map(TLMM_PHYS, TLMM_SIZE);
	gcc = ml_io_map(GCC_PHYS, GCC_SIZE);
	cmd_db = ml_io_map(CMD_DB_PHYS, CMD_DB_SIZE);
	rsc = ml_io_map(RSC_PHYS, RSC_SIZE);
	say("the cameras, level %u (%u s after the start)\n", level, delay_s);
	{
		static const char *const names[] = { "B2B_E0", "L14B_E0", "L3M_E1", "L5M_E1", "L1M_E1", "L7M_E1", "L6M_E1", "L2M_E1",
			                             "xo.lvl", "mmcx.lvl" };
		char text[180];
		int n = 0;

		for (unsigned i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
			n += snprintf(text + n, sizeof(text) - (size_t)n, " %s=%#x", names[i], rpmh_address(names[i]));
		}
		say("command database:%s\n", text);
	}
	for (unsigned i = 0; i < 2; i++) {
		show_pins(&sensors[i]);
	}
	/* the MCLK controller is read only once its bus clock is seen running: an unclocked read would end the system */
	mclkcc_usable = gcc_branch(GCC_CAM_BIST_MCLK_AHB, "cam_bist_mclk_ahb", level >= 2);
	(void)gcc_branch(GCC_CAMERA_AHB, "camera_ahb", false);
	(void)gcc_branch(GCC_CAMERA_XO, "camera_xo", false);
	if (mclkcc_usable) {
		mclkcc = ml_io_map(MCLKCC_PHYS, MCLKCC_SIZE);
		mclkcc_dump();
	} else {
		say("the MCLK controller's bus clock is not running: the controller is not read\n");
	}
	if (level >= 2) {
		uint32_t xo = rpmh_address("xo.lvl");

		/* the crystal the MCLKs come from: an RPMh clock its users vote for (dada: no MCLK ran without it) */
		if (xo) {
			uint32_t three = 3;

			say("crystal (xo.lvl 3): %s\n", rpmh_write(&xo, &three, 1) ? "voted" : "NOT VOTED");
		}
		uint32_t titan = 1, with_sensors = level == 2;
		bool top_on = false;

		(void)PE_parse_boot_argn("cam8_titan", &titan, sizeof(titan));
		(void)PE_parse_boot_argn("cam8_sensors", &with_sensors, sizeof(with_sensors));
		if (titan || level >= 3) {
			top_on = titan_top();
			say("the camera's top power domain: %s\n", top_on ? "on" : "NOT ON");
		}
		if (with_sensors) {
			for (unsigned i = 0; i < 2; i++) {
				if (only == 0 || only == i + 1) {
					run_sensor(&sensors[i], keep && (only == i + 1 || i == 1));
				}
			}
			if (mclkcc_usable) {
				mclkcc_dump();
			}
		}
		if (level >= 3) {
			/* nothing of the path is read unless its power domain is on and every clock of it is seen running */
			if (!top_on) {
				say("path: the top power domain is off: the path is not touched\n");
			} else if (!path_clocks()) {
				say("path: a clock of the path did not come on: its blocks are not read\n");
			} else {
				path_versions();
				if (level == 4 && cam_memory_on(CAM_BYTES)) {
					path_try();
				} else if (level >= 7 && cam_memory_on(NBUF * SN_FRAME)) {
					/* the camera for iOS: a stream each time /dev/hakios-camera is opened, for as long as it is */
					/*
					 * 11-13: the camera SENSOR asked for (links[]; before any, cam8_cam's), switched
					 * while streaming (the stream ends, the next one starts on the other sensor). A run
					 * that ends by itself (a stall, a sensor that does not answer) leaves reads failing
					 * (EIO) until the device is closed or another camera is asked for; after 6 such
					 * runs the camera stays off.
					 */
					unsigned failed_runs = 0;

					if (cam_node_made || cam_dev_make()) {
						while (failed_runs < 6) {
							lck_mtx_lock(cam_mtx);
							while (!cam_want) {
								(void)msleep(&cam_want, cam_mtx, 0, "hakcamw", NULL);
							}
							cur = &links[cam_link_want >= 0 ? cam_link_want : first_link];
							cam_fault = false;
							lck_mtx_unlock(cam_mtx);
							sensor_run();
							/*
							 * (12-03) a run of 5 s or more streamed: the failed runs before it are forgiven (else 6
							 * failed starts over a whole boot -- the ultra wide's that send nothing now and then --
							 * left the camera off until the next boot)
							 */
							if (run_ms() >= 5000) {
								failed_runs = 0;
							}
							lck_mtx_lock(cam_mtx);
							if (cam_want && (cam_link_want < 0 || &links[cam_link_want] == cur)) {
								failed_runs++;
								say("ios: the %s's stream ended by itself (%u): reads fail until a close or "
								    "another camera\n", cur->name, failed_runs);
								cam_fault = true;
								wakeup(&ready_seq);
								while (cam_want && (cam_link_want < 0 || &links[cam_link_want] == cur)) {
									(void)msleep(&cam_want, cam_mtx, 0, "hakcamf", NULL);
								}
							}
							lck_mtx_unlock(cam_mtx);
						}
						say("ios: %u failed runs: the camera stays off for the rest of the run\n", failed_runs);
					}
				} else if (level >= 5 && level <= 6 && cam_memory_on(level >= 6 ? 2 * SN_FRAME : SN_FRAME)) {
					/* cam8_cams: a mask of links[] run one after the other (e.g. 14 = ultra, wide, tele) */
					uint32_t mask = 1u << first_link;

					(void)PE_parse_boot_argn("cam8_cams", &mask, sizeof(mask));
					for (unsigned i = 0; i < NLINKS; i++) {
						if (mask & (1u << i)) {
							cur = &links[i];
							sensor_run();
							/* the last frame read by the PC before the next camera's first */
							for (int w = 0; w < 100 && cam_frame_state == 2; w++) {
								ms(100);
							}
						}
					}
				}
				cam_memory_off();
			}
		}
	}
	say("done\n");
}

void hakios_cam8_init(void);

void
hakios_cam8_init(void)
{
	thread_t thread;
	uint32_t cam = 0;
	bool by_cam8 = PE_parse_boot_argn("cam8", &level, sizeof(level));

	/*
	 * (12377) cam=5 -- upstream's "the cameras for Darwin", for which the loader makes the camera's nodes -- is cam8=7
	 * here, so that the nodes and the device come together. A cam8=N given wins (cam8=0: off).
	 */
	if (!by_cam8) {
		level = PE_parse_boot_argn("cam", &cam, sizeof(cam)) && cam == 5 ? 7 : 0;
	}
	if (level == 0) {
		return;
	}
	if (!hakios_board_has(HAKIOS_HAS_CAMERA_SM8850)) {
		if (by_cam8) {
			say("disabled: this board's board.dts lists no \"camera-sm8850\" (cam8=%u)\n", level);
		}
		level = 0;
		return;
	}
	(void)PE_parse_boot_argn("cam8_i2c_us", &i2c_half_us, sizeof(i2c_half_us));
	(void)PE_parse_boot_argn("cam8_diag", &cam_diag, sizeof(cam_diag));
	if (i2c_half_us == 0 || i2c_half_us > 50) {
		i2c_half_us = 5;
	}
	nanoseconds_to_absolutetime((uint64_t)i2c_half_us * 1000, &i2c_half_ticks);
	(void)PE_parse_boot_argn("cam8_pause_max", &pause_max, sizeof(pause_max));
	(void)PE_parse_boot_argn("cam8_43", &cam_43, sizeof(cam_43));
	say("started by %s: level %u (I2C half-bit %u us = %llu ticks%s; table pauses %s)\n", by_cam8 ? "cam8=N" : "cam=5", level,
	    i2c_half_us, i2c_half_ticks, cam_diag ? ", cam8_diag" : "", pause_max ? "capped" : "as traced");
	if (kernel_thread_start(camera_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}
