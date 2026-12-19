/*
 * (core8 stage 2) How the kernel's own UFS driver writes (drivers/board/ufshc.c: ufshc_windows_set, ufshc_write,
 * ufshc_sync, ufshc_own) and how it looks at the SMMU (hc_smmu_check), against a model of the controller as in
 * ufs_native_read_test.c -- its registers memory of the test's own, a thread that does what a rung slot says: READ(10)
 * from a unit, WRITE(10) into it, SYNCHRONIZE CACHE counted -- and a model SMMU whose registers and tables are memory
 * of the test's own too. What is tested: nothing written before windows are set and writes turned on, windows set once
 * and only if sane, every write inside one window or not sent at all, force unit access on every write, a flush only of
 * a unit with a window, an error answered taken as one, the list kept in when it is this kernel's for the run, and the
 * SMMU's every way of taking the stream.
 *
 *   ufs_native_write_test SCENARIO
 */
#include <stdarg.h>
#include <unistd.h>

#include "fakekernel.h"

void loader_log_putc(char c);

static void
said(const char *format, ...)
{
	char line[768];
	va_list arguments;

	va_start(arguments, format);
	vsnprintf(line, sizeof(line), format, arguments);
	va_end(arguments);
	for (const char *c = line; *c != 0; c++) {
		loader_log_putc(*c);
	}
}

#pragma GCC diagnostic ignored "-Wunused-function"
#pragma GCC diagnostic ignored "-Wformat"
#define printf said
#define HAKIOS_MMIO_TEST 1
#include "board/ufshc.c"
#undef printf

vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size __unused) { return phys_addr; }
vm_offset_t ml_io_map_unmappable(vm_offset_t p, vm_size_t s __unused, unsigned int f __unused) { return p; }
uint64_t kvtophys(vm_offset_t va) { return va; }
boolean_t pmap_valid_address(uint64_t addr __unused) { return TRUE; }
static unsigned flushed;
void FlushPoC_DcacheRegion(vm_offset_t va __unused, size_t length __unused) { flushed++; }
boolean_t ml_set_interrupts_enabled(boolean_t enable __unused) { return FALSE; }
unsigned int cpu_broadcast_xcall(uint32_t *s __unused, boolean_t x __unused, void (*f)(void *) __unused, void *p __unused) { return 0; }

extern char log_text[];
static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)

/* ---- the controller ------------------------------------------------------------------------------------- */

#define LIST_PA         0x8a000000u
#define BUFFER          (16 * BLOCK)
#define MOST            4
#define UNIT_BLOCKS     512                     /* 2 MiB a unit */

static volatile uint32_t registers[UFSHC_SIZE / 4];
static uint32_t utrd[MOST][8], ucd[MOST][(UCD_PRDT + 16 * 8) / 4];
static uint8_t data[MOST][BUFFER];
static uint8_t unit[8][UNIT_BLOCKS * BLOCK];
static volatile uint32_t take_back;
static volatile unsigned commands, syncs_seen;
static volatile uint8_t ocs_given;
static struct { uint8_t lun, op, cdb1, flags; uint32_t lba, blocks, dw0, expected; } asked[64];

#define REG(r)          registers[(r) / 4]

uint32_t
hakios_test_rd(vm_offset_t address)
{
	return __atomic_load_n(&registers[(address - hc) / 4], __ATOMIC_ACQUIRE);
}

void
hakios_test_wr(vm_offset_t address, uint32_t value)
{
	switch (address - hc) {
	case UFSHC_UTRLDBR:
		__atomic_or_fetch(&REG(UFSHC_UTRLDBR), value, __ATOMIC_RELEASE);
		return;
	case UFSHC_UTRLCLR:
		__atomic_and_fetch(&REG(UFSHC_UTRLDBR), value, __ATOMIC_RELEASE);
		return;
	case UFSHC_UTRLCNR:
		__atomic_and_fetch(&REG(UFSHC_UTRLCNR), ~value, __ATOMIC_RELEASE);
		return;
	}
	__atomic_store_n(&registers[(address - hc) / 4], value, __ATOMIC_RELEASE);
}

static uint8_t
made_up(uint8_t lun, uint64_t at)
{
	return (uint8_t)(at * 7 + at / BLOCK + lun * 31);
}

/* the command in a slot done: READ(10), WRITE(10) (from the buffers its PRD table names) or SYNCHRONIZE CACHE */
static void
do_slot(unsigned slot)
{
	const uint8_t *u = (const uint8_t *)ucd[slot];
	uint8_t *r = (uint8_t *)ucd[slot] + UCD_RESPONSE;
	uint32_t lba = (uint32_t)u[18] << 24 | u[19] << 16 | u[20] << 8 | u[21], blocks = (uint32_t)u[23] << 8 | u[24];
	uint32_t entries = utrd[slot][7] & 0xffff;
	uint8_t lun = u[2], op = u[16], status = 0;
	uint64_t at = (uint64_t)lba * BLOCK;

	if (commands < 64) {
		asked[commands].lun = lun;
		asked[commands].op = op;
		asked[commands].cdb1 = u[17];
		asked[commands].flags = u[1];
		asked[commands].lba = lba;
		asked[commands].blocks = blocks;
		asked[commands].dw0 = utrd[slot][0];
		asked[commands].expected = (uint32_t)u[12] << 24 | u[13] << 16 | u[14] << 8 | u[15];
	}
	commands++;
	if (op == 0x35) {
		syncs_seen++;
	} else if (lun >= 8 || lba + blocks > UNIT_BLOCKS) {
		status = 0x02;
	} else {
		for (uint32_t n = 0; n < entries; n++) {
			const uint32_t *prd = ucd[slot] + (UCD_PRDT + 16 * n) / 4;
			uint8_t *buf = (uint8_t *)(uintptr_t)((uint64_t)prd[1] << 32 | prd[0]);

			for (uint32_t i = 0; i <= prd[3]; i++, at++) {
				if (op == 0x2a) {
					unit[lun][at] = buf[i];
				} else {
					buf[i] = unit[lun][at];
				}
			}
		}
	}
	memset(r, 0, 64);
	r[0] = UPIU_RESPONSE;
	r[3] = u[3];
	r[7] = status;
	utrd[slot][2] = ocs_given;
}

static void *
controller(void *unused __unused)
{
	for (;;) {
		uint32_t db = __atomic_load_n(&REG(UFSHC_UTRLDBR), __ATOMIC_ACQUIRE);
		unsigned slot;

		if (db == 0) {
			usleep(5);
			continue;
		}
		slot = (unsigned)__builtin_ctz(db);
		do_slot(slot);
		__atomic_and_fetch(&REG(UFSHC_UTRLDBR), ~(1u << slot), __ATOMIC_RELEASE);
	}
	return NULL;
}

static void
in_with(unsigned slots)
{
	pthread_t thread;
	thread_t poller;

	hc = (vm_offset_t)registers;
	REG(UFSHC_UTRLBA) = LIST_PA;
	REG(UFSHC_UTRLBAU) = 0;
	REG(UFSHC_UTRLRSR) = 1;
	hc_list_lo = LIST_PA;
	hc_list_hi = 0;
	hc_loader.take_back = &take_back;
	for (unsigned i = 0; i < slots; i++) {
		hc_slots[i] = (struct hc_slot){ .number = i, .utrd = utrd[i], .ucd = ucd[i], .ucd_pa = (uint64_t)(uintptr_t)ucd[i],
			                        .data = data[i], .data_pa = (uint64_t)(uintptr_t)data[i] };
	}
	hc_free = (1u << slots) - 1;
	hc_slot_buffer = BUFFER;
	ufshc_set_luns(1u << 0 | 1u << 4);
	hc_usable = hc_in = hc_proven = true;
	for (unsigned l = 0; l < 8; l++) {
		for (uint64_t i = 0; i < sizeof(unit[l]); i++) {
			unit[l][i] = made_up((uint8_t)l, i);
		}
	}
	pthread_create(&thread, NULL, controller, NULL);
	if (kernel_thread_start(hc_poller, NULL, &poller) == KERN_SUCCESS) {
		thread_deallocate(poller);
	}
}

static const struct ufshc_window two[] = { { 0, 100, 64 }, { 4, 10, 8 } };

static void
fill(uint8_t *b, uint64_t n, uint8_t seed)
{
	for (uint64_t i = 0; i < n; i++) {
		b[i] = (uint8_t)(i * 13 + seed + i / BLOCK);
	}
}

static bool
untouched(uint8_t lun, uint64_t from_block, uint64_t blocks)
{
	for (uint64_t i = from_block * BLOCK; i < (from_block + blocks) * BLOCK; i++) {
		if (unit[lun][i] != made_up(lun, i)) {
			return false;
		}
	}
	return true;
}

/* ---- scenarios: writes ---------------------------------------------------------------------------------- */

/* before windows are set and writes turned on, nothing: no write, no flush, nothing rung */
static void
off_by_default(void)
{
	static uint8_t b[BLOCK];

	in_with(2);
	CHECK(ufshc_write(0, 100, b, 1) == EPERM && ufshc_sync(0) == EPERM && commands == 0, "nothing without windows: %u", commands);
	ufshc_writes_enable(true);
	CHECK(!hc_writes_on && ufshc_write(0, 100, b, 1) == EPERM && commands == 0, "not turned on without windows");
	CHECK(ufshc_windows_set(two, 2) == 0, "set: %s", log_text);
	CHECK(ufshc_write(0, 100, b, 1) == EPERM && commands == 0, "set, not yet on: nothing");
	CHECK(logged("REFUSED") || logged("writes are off"), "said: %s", log_text);
	CHECK(untouched(0, 0, UNIT_BLOCKS) && untouched(4, 0, UNIT_BLOCKS), "the units as they were");
}

/* windows: once a run, and only sane ones */
static void
windows_once(void)
{
	const char *c = getenv("UFS_CASE");
	int k = c != NULL ? atoi(c) : 0;
	static const struct ufshc_window overlap[] = { { 0, 100, 64 }, { 0, 163, 2 } };
	static const struct ufshc_window touching[] = { { 0, 100, 64 }, { 0, 164, 2 }, { 4, 100, 64 } };
	static const struct ufshc_window bad_lun[] = { { 8, 0, 1 } };
	static const struct ufshc_window empty[] = { { 0, 5, 0 } };
	static const struct ufshc_window huge[] = { { 0, 0xffffffffull, 2 } };

	in_with(1);
	if (k == 0) {
		CHECK(ufshc_windows_set(overlap, 2) != 0 && !hc_win_sealed, "overlapping: refused");
	} else if (k == 1) {
		CHECK(ufshc_windows_set(bad_lun, 1) != 0 && !hc_win_sealed, "LUN 8: refused");
	} else if (k == 2) {
		CHECK(ufshc_windows_set(empty, 1) != 0 && !hc_win_sealed, "no blocks: refused");
	} else if (k == 3) {
		CHECK(ufshc_windows_set(huge, 1) != 0 && !hc_win_sealed, "past WRITE(10)'s reach: refused");
	} else if (k == 4) {
		CHECK(ufshc_windows_set(NULL, 0) != 0 && !hc_win_sealed, "none: refused");
	} else {
		CHECK(ufshc_windows_set(touching, 3) == 0 && hc_win_sealed && hc_win_n == 3, "touching ones: taken");
		CHECK(ufshc_windows_set(two, 2) == EBUSY && hc_win_n == 3, "and never set again");
		CHECK(hc_window_has(hc_win, hc_win_n, 0, 160, 4) && !hc_window_has(hc_win, hc_win_n, 0, 160, 6),
		    "a span across two windows that touch is in neither");
	}
}

/* a write inside a window: WRITE(10) with force unit access, a bufferful a command, the bytes where they belong */
static void
a_write(void)
{
	static uint8_t b[40 * BLOCK], back[40 * BLOCK];

	in_with(2);
	CHECK(ufshc_windows_set(two, 2) == 0, "set");
	ufshc_writes_enable(true);
	fill(b, sizeof(b), 3);
	CHECK(ufshc_write(0, 110, b, 40) == 0, "written: %s", log_text);
	CHECK(commands == 3 && asked[0].lba == 110 && asked[0].blocks == 16 && asked[1].lba == 126 && asked[2].lba == 142 &&
	    asked[2].blocks == 8, "16, 16 and 8: %u commands", commands);
	for (unsigned i = 0; i < 3; i++) {
		CHECK(asked[i].op == 0x2a && asked[i].cdb1 == CDB_FUA && asked[i].flags == UPIU_FLAG_WRITE &&
		    (asked[i].dw0 & UTRD_DD_MASK) == UTRD_DD_OUT && asked[i].expected == asked[i].blocks * BLOCK,
		    "command %u: WRITE(10), FUA, the W flag, data out, its length", i);
	}
	CHECK(memcmp(unit[0] + 110 * BLOCK, b, sizeof(b)) == 0, "the bytes on the unit");
	CHECK(untouched(0, 0, 110) && untouched(0, 150, UNIT_BLOCKS - 150) && untouched(4, 0, UNIT_BLOCKS), "and nothing else");
	CHECK(flushed >= 3, "each bufferful out of the cache before the doorbell: %u", flushed);
	CHECK(ufshc_read(0, 110 * BLOCK, back, sizeof(back)) == 0 && memcmp(back, b, sizeof(b)) == 0, "read back");
	CHECK(hc_writes == 3 && hc_write_bytes == sizeof(b) && hc_write_errors == 0, "counted");
	CHECK(ufshc_sync(0) == 0 && syncs_seen == 1 && asked[commands - 1].op == 0x35 && asked[commands - 1].lun == 0 &&
	    (asked[commands - 1].dw0 & UTRD_DD_MASK) == UTRD_DD_NONE && asked[commands - 1].expected == 0, "a flush of the unit");
	CHECK(hc_free == 3 && hc_in_flight == 0, "the slots free again");
}

/* outside a window, or across its edge, or on another unit: nothing sent at all, nothing written */
static void
outside_refused(void)
{
	static uint8_t b[20 * BLOCK];
	static const struct { uint8_t lun; uint64_t lba, blocks; } ways[] = {
		{ 0, 99, 1 }, { 0, 99, 2 }, { 0, 163, 2 }, { 0, 164, 1 }, { 4, 100, 1 }, { 3, 100, 1 }, { 4, 9, 2 }, { 4, 17, 2 },
		{ 0, 100, 0 }, { 0, 0x100000064ull, 1 },
	};

	in_with(2);
	CHECK(ufshc_windows_set(two, 2) == 0, "set");
	ufshc_writes_enable(true);
	for (unsigned i = 0; i < sizeof(ways) / sizeof(ways[0]); i++) {
		CHECK(ufshc_write(ways[i].lun, ways[i].lba, b, ways[i].blocks) == EPERM, "way %u refused", i);
	}
	CHECK(ufshc_write(0, 100, NULL, 1) == EPERM, "no bytes: refused");
	CHECK(ufshc_sync(3) == EPERM && ufshc_sync(1) == EPERM, "no flush of a unit without a window");
	CHECK(commands == 0 && untouched(0, 0, UNIT_BLOCKS) && untouched(4, 0, UNIT_BLOCKS), "nothing sent: %u", commands);
	CHECK(hc_write_refused >= 10 && logged("REFUSED"), "counted and said: %llu: %s", (unsigned long long)hc_write_refused, log_text);
	/* and the edges themselves pass */
	CHECK(ufshc_write(0, 100, b, 1) == 0 && ufshc_write(0, 163, b, 1) == 0 && ufshc_write(4, 10, b, 8) == 0, "the edges pass");
	ufshc_writes_enable(false);
	CHECK(ufshc_write(0, 100, b, 1) == EPERM, "and nothing once turned off");
}

/* an error answered: the write fails, counted; the slot free again */
static void
a_write_that_fails(void)
{
	static uint8_t b[BLOCK];

	in_with(1);
	CHECK(ufshc_windows_set(two, 2) == 0, "set");
	ufshc_writes_enable(true);
	ocs_given = 0x0f;
	CHECK(ufshc_write(0, 100, b, 1) == EIO && hc_write_errors == 1, "failed, counted: %s", log_text);
	ocs_given = 0;
	CHECK(hc_free == 1 && ufshc_write(0, 100, b, 1) == 0, "the slot free again, and the next one goes");
	hc_in = false;
	CHECK(ufshc_write(0, 100, b, 1) == ENXIO && ufshc_sync(0) == ENXIO, "nothing with the list out");
}

/* the list this kernel's for the run: not put out, whoever asks */
static void
own_keeps_it(void)
{
	in_with(1);
	ufshc_own(true);
	CHECK(ufshc_switch_out("the test") == EPERM && hc_in && logged("not put out"), "kept in: %s", log_text);
	ufshc_own(false);
}

/* ufs_ah8=: the link's own sleep. Set only with the list this kernel's, as Linux encodes it; off on an error; awake at the end */
static void
sleeps_when_idle(void)
{
	static uint8_t b[BLOCK];
	const char *given = getenv("UFS_CASE");
	unsigned way = given != NULL ? (unsigned)atoi(given) : 0;
	struct hc_cmd c;

	in_with(2);
	REG(UFSHC_CAP) = CAP_64AS | CAP_AH8 | 31;
	REG(UFSHC_IS) = 1u << 10;
	CHECK(ufshc_windows_set(two, 2) == 0, "set");
	ufshc_writes_enable(true);
	switch (way) {
	case 0:         /* not asked for: never touched */
		ufshc_own(true);
		CHECK(REG(UFSHC_AHIT) == 0 && !hc_sleeps_idle, "AHIT %08x", REG(UFSHC_AHIT));
		return;
	case 1:         /* a controller without it */
		boot_args = "ufs_ah8=5000";
		REG(UFSHC_CAP) = CAP_64AS | 31;
		ufshc_own(true);
		CHECK(REG(UFSHC_AHIT) == 0 && logged("no auto-hibernate"), "AHIT %08x: %s", REG(UFSHC_AHIT), log_text);
		return;
	case 2:         /* HyperOS's 5 ms, 500 times 10 us; and off again when the list may go out */
		boot_args = "ufs_ah8=5000";
		CHECK(REG(UFSHC_AHIT) == 0, "not before the list is this kernel's");
		ufshc_own(true);
		CHECK(REG(UFSHC_AHIT) == (1u << 10 | 500) && hc_sleeps_idle, "AHIT %08x", REG(UFSHC_AHIT));
		CHECK(ufshc_write(0, 100, b, 1) == 0 && ufshc_read(0, 100 * BLOCK, b, BLOCK) == 0 && hc_sleeps_idle, "works on");
		ufshc_own(false);
		CHECK(REG(UFSHC_AHIT) == 0 && !hc_sleeps_idle, "off: %08x", REG(UFSHC_AHIT));
		return;
	case 3:         /* a hibernate that failed: the command's own result stands, no more sleep */
		boot_args = "ufs_ah8=5000";
		ufshc_own(true);
		REG(UFSHC_IS) |= 1u << 6;
		CHECK(ufshc_write(0, 100, b, 1) == 0, "the write went");
		CHECK(REG(UFSHC_AHIT) == 0 && !hc_sleeps_idle && hc_sleep_errors == 1 && logged("no more of it"), "off: %s", log_text);
		return;
	case 4:         /* the bit there before: not this one's */
		boot_args = "ufs_ah8=5000";
		REG(UFSHC_IS) |= 1u << 6;
		ufshc_own(true);
		CHECK(ufshc_write(0, 100, b, 1) == 0 && hc_sleeps_idle, "still on");
		return;
	case 5:         /* the end: one command to wake the link, then the timer stopped */
		boot_args = "ufs_ah8=5000";
		ufshc_own(true);
		hc_make_tur(&c, 0, SLOT_PROOF);
		CHECK(hc_place(&hc_slots[SLOT_PROOF], &c, 0) == 0, "placed");
		hc_sleep_end();
		CHECK(commands == 1 && asked[0].op == 0x00 && REG(UFSHC_UTRLDBR) == 0, "a TEST UNIT READY: %u", commands);
		CHECK(REG(UFSHC_AHIT) == 0 && !hc_sleeps_idle, "AHIT %08x", REG(UFSHC_AHIT));
		hc_sleep_end();
		CHECK(commands == 1, "once");
		return;
	default:        /* the longest, and more than it */
		boot_args = "ufs_ah8=99000000";
		ufshc_own(true);
		CHECK(REG(UFSHC_AHIT) == (3u << 10 | 1000), "AHIT %08x", REG(UFSHC_AHIT));
		return;
	}
}

/* the dry run's question: inside the windows given (not the driver's own), in bufferfuls */
static void
the_dry_runs_question(void)
{
	static const struct ufshc_window w[] = { { 0, 1000, 1000 } };

	in_with(1);
	CHECK(ufshc_write_check(w, 1, 0, 1000, 1000) == 0 && ufshc_write_check(w, 1, 0, 999, 2) == EPERM &&
	    ufshc_write_check(w, 1, 1, 1000, 1) == EPERM && ufshc_write_check(NULL, 0, 0, 1000, 1) == EPERM, "answered");
	CHECK(commands == 0 && !hc_win_sealed, "nothing sent, nothing set");
}

/* ---- scenarios: the SMMU -------------------------------------------------------------------------------- */

static _Alignas(65536) uint32_t smmu[0x10000 / 4];      /* global space (2 pages of 4 KB) + context banks */
static _Alignas(4096) uint64_t l0[512], l1[512], l2[512], l3[512];

static void
smmu_model(uint32_t scr0, uint32_t smr, uint32_t s2cr)
{
	memset(smmu, 0, sizeof(smmu));
	hc_smmu_pa = (uint64_t)(uintptr_t)smmu;
	hc_sid = 0x60;
	smmu[0x000 / 4] = scr0;
	smmu[0x020 / 4] = 8;                            /* IDR0: 8 stream match groups */
	smmu[0x024 / 4] = 0;                            /* IDR1: 4 KB pages, 2 global pages */
	smmu[0x800 / 4 + 3] = smr;                      /* group 3 */
	smmu[0xc00 / 4 + 3] = s2cr;
}

/* context bank 1, stage 1, 48 bits (a walk from level 0, as host addresses need), translating; its tables map buffer
 * `b`'s pages to themselves, or `skew` off */
static void
smmu_bank(uint32_t sctlr, uint64_t pa, uint64_t len, uint64_t skew)
{
	uint32_t *cb = smmu + (2 + 1) * 0x1000 / 4;
	uint64_t i0 = (pa >> 39) & 511, i1 = (pa >> 30) & 511, i2 = (pa >> 21) & 511;

	smmu[(0x1000 + 4 * 1) / 4] = 1u << 16;          /* CBAR: stage 1, stage 2 bypassed */
	smmu[(0x1000 + 0x800 + 4 * 1) / 4] = 1;         /* CBA2R: AArch64 */
	cb[0] = sctlr;
	cb[0x30 / 4] = 64 - 48;                         /* TCR: T0SZ 16, TG0 4 KB */
	cb[0x20 / 4] = (uint32_t)(uintptr_t)l0;
	cb[0x24 / 4] = (uint32_t)((uint64_t)(uintptr_t)l0 >> 32);
	memset(l0, 0, sizeof(l0));
	memset(l1, 0, sizeof(l1));
	memset(l2, 0, sizeof(l2));
	memset(l3, 0, sizeof(l3));
	l0[i0] = (uint64_t)(uintptr_t)l1 | 3;
	l1[i1] = (uint64_t)(uintptr_t)l2 | 3;
	l2[i2] = (uint64_t)(uintptr_t)l3 | 3;
	for (uint64_t at = pa & ~0xfffULL; at < pa + len; at += 0x1000) {
		l3[(at >> 12) & 511] = ((at + skew) & 0x0000fffffffff000ULL) | 0x403;   /* (page, AF) */
	}
}

static void
smmu_ways(void)
{
	static _Alignas(4096) uint8_t buf[3 * 4096];
	struct hc_range r = { (uint64_t)(uintptr_t)buf, sizeof(buf) };
	uint32_t sid_smr = 1u << 31 | 0x60;
	const char *c = getenv("UFS_CASE");
	int k = c != NULL ? atoi(c) : 0;

	in_with(1);
	/* (the buffer and the tables in one 2 MiB block, below 2^48: one table a level reaches them) */
	CHECK((((uint64_t)(uintptr_t)buf) >> 48) == 0 && ((uintptr_t)buf >> 21) == (((uintptr_t)buf + sizeof(buf) - 1) >> 21),
	    "the model's tables reach the buffer: %p", (void *)buf);
	switch (k) {
	case 0:
		smmu_model(1, 0, 0);                    /* (CLIENTPD: off as a whole) */
		CHECK(hc_smmu_check(&r, 1) == NULL && logged("off as a whole"), "off: %s", log_text);
		break;
	case 1:
		smmu_model(0, 0, 0);                    /* (no group; unmatched streams bypass) */
		CHECK(hc_smmu_check(&r, 1) == NULL && logged("bypass"), "unmatched, bypass: %s", log_text);
		break;
	case 2:
		smmu_model(1u << 10, 0, 0);             /* (no group; unmatched streams fault) */
		CHECK(hc_smmu_check(&r, 1) != NULL && logged("FAULT"), "unmatched, fault: refused: %s", log_text);
		break;
	case 3:
		smmu_model(0, sid_smr, 1u << 16);       /* (S2CR: bypass) */
		CHECK(hc_smmu_check(&r, 1) == NULL && logged("bypasses translation"), "bypass: %s", log_text);
		break;
	case 4:
		smmu_model(0, sid_smr, 2u << 16);       /* (S2CR: fault) */
		CHECK(hc_smmu_check(&r, 1) != NULL, "faults: refused");
		break;
	case 5:
		smmu_model(0, sid_smr, 0 | 1);          /* (translate, bank 1) */
		smmu_bank(0, r.pa, r.len, 0);           /* (its translation off) */
		CHECK(hc_smmu_check(&r, 1) == NULL && logged("its translation is off"), "translation off: %s", log_text);
		smmu[0x800 / 4 + 5] = 1u << 31 | 0x40 | (0x20u << 16);   /* (another group, matching 0x60 by its mask, that differs) */
		smmu[0xc00 / 4 + 5] = 2u << 16;
		CHECK(hc_smmu_check(&r, 1) != NULL && logged("matched by two groups that differ"), "two groups: refused: %s", log_text);
		break;
	case 6:
		smmu_model(0, sid_smr, 1);
		smmu_bank(1, r.pa, r.len, 0);           /* (one to one) */
		CHECK(hc_smmu_check(&r, 1) == NULL && logged("map all 3 pages"), "one to one: %s", log_text);
		break;
	case 7:
		smmu_model(0, sid_smr, 1);
		smmu_bank(1, r.pa, r.len - 4096, 0);    /* (the last page not mapped) */
		CHECK(hc_smmu_check(&r, 1) != NULL && logged("not mapped"), "a page not mapped: refused: %s", log_text);
		break;
	case 8:
		smmu_model(0, sid_smr, 1);
		smmu_bank(1, r.pa, r.len, 0x100000);    /* (mapped elsewhere) */
		CHECK(hc_smmu_check(&r, 1) != NULL && logged("mapped elsewhere"), "skewed: refused: %s", log_text);
		break;
	default:
		smmu_model(0, sid_smr, 1);
		smmu_bank(1, r.pa, r.len, 0);
		smmu[(0x1000 + 4 * 1) / 4] = 3u << 16;  /* (nested) */
		CHECK(hc_smmu_check(&r, 1) != NULL, "nested: refused");
		hc_smmu_skip = 1;
		CHECK(hc_smmu_check(&r, 1) == NULL && logged("not looked at"), "ufs_smmu=0: not looked at");
		break;
	}
	CHECK(commands == 0, "nothing sent to the controller");
}

int
main(int argc, char **argv)
{
	static const struct { const char *name; void (*run)(void); unsigned cases; } scenarios[] = {
		{ "off_by_default", off_by_default, 1 }, { "windows_once", windows_once, 6 }, { "a_write", a_write, 1 },
		{ "outside_refused", outside_refused, 1 }, { "a_write_that_fails", a_write_that_fails, 1 },
		{ "own_keeps_it", own_keeps_it, 1 }, { "sleeps_when_idle", sleeps_when_idle, 7 }, { "the_dry_runs_question", the_dry_runs_question, 1 }, { "smmu_ways", smmu_ways, 10 },
	};

	if (argc < 2) {
		for (unsigned i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
			for (unsigned c = 0; c < scenarios[i].cases; c++) {
				if (scenarios[i].cases == 1) {
					printf("%s\n", scenarios[i].name);
				} else {
					printf("%s:%u\n", scenarios[i].name, c);
				}
			}
		}
		return 0;
	}
	for (unsigned i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
		size_t length = strlen(scenarios[i].name);

		if (strncmp(argv[1], scenarios[i].name, length) == 0 && (argv[1][length] == 0 || argv[1][length] == ':')) {
			if (argv[1][length] == ':') {
				setenv("UFS_CASE", argv[1] + length + 1, 1);
			}
			if (freopen("/dev/null", "w", stdout) == NULL) {
				return 2;
			}
			scenarios[i].run();
			fprintf(stderr, "%-24s %s\n", argv[1], failures ? "FAILED" : "ok");
			return failures ? 1 : 0;
		}
	}
	fprintf(stderr, "no scenario %s\n", argv[1]);
	return 2;
}
