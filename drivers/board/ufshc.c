/*
 * The phone's UFS host controller, driven from this kernel -- read only, next to UEFI's driver.
 *
 * Reading the storage through the loader (board/ufs.c) is one request at a time: Qualcomm's
 * UFSDxe reads synchronously on core 0, and its transfer request list has room for one request
 * only (UTRLBA points at a single descriptor, with UFSDxe's command descriptor right behind it,
 * where slots 8.. would be). The controller takes 32 at once. So for the length of a run this
 * kernel puts a list of its own into the controller: with nothing in flight, the list is stopped
 * (UTRLRSR 0), UTRLBA/UTRLBAU are pointed at the new one, the list is started again; at the end
 * (hakios_ufs_quiesce, from loader_return), what is in flight is waited for, the list stopped,
 * UEFI's address written back, the list started. The list and its command descriptors are in
 * memory the loader owns (it offers it in its page, with UEFI's address); the loader checks the
 * address on every way back from a run and puts UEFI's back itself if the kernel did not
 * (xnuloader/loader.c, hc_take_back), and neither reads nor writes for the kernel or for its log
 * while another list is in. While this kernel's list is in, it asks the loader for nothing.
 *
 * Nothing else of the controller is changed: no reset, no link startup, no UIC command, no
 * interrupt enable, aggregation, clock or power setting; the task management list is not
 * touched; IS and UTRLCNR are only read. UTRLCLR is written only to clear this kernel's own
 * slots when they do not finish at the end.
 *
 * Read only by construction: a command is made in a buffer of its own, and only one that passes
 * ufshc_permitted() is ever written into a slot; what the slot then holds is read back and must
 * be the same and pass again before the doorbell is rung. The whitelist checks three things of
 * every command: the SCSI operation (READ(10)/READ(16), TEST UNIT READY, REQUEST SENSE, INQUIRY,
 * READ CAPACITY(10/16), nothing else -- no query, no task management, no NOP), the data
 * direction in the request descriptor (from the device or none, never to it), and the command
 * UPIU's flags (never W); and the logical unit: never a well-known one (REPORT LUNS, BOOT, RPMB,
 * the device), and only those reads are allowed to go to now (ufshc_set_luns: LUN 0, where the
 * Darwin volume is, unless a comparison with the loader's reads asks for more). A read's length in
 * the CDB must be what the UPIU expects. It is tried at the probe on made-up commands that must
 * pass or be refused. This file builds READ(10) and TEST UNIT READY only.
 *
 * Every slot of this list holds a whitelisted command at all times: TEST UNIT READY until it is
 * used for a read. Slot 0 is kept for the proof that the controller does read this list: after
 * every switch, before any read, slot 0's TEST UNIT READY is rung and must come back in this
 * list (its status written here). Were the controller still reading UEFI's list, the doorbell
 * would run UEFI's slot 0 instead -- so first UEFI's slot 0 must hold a read too (it does: the
 * loader's last use of the storage before a run is reading back the log it wrote), and the
 * proof costs nothing either way. Reads go in slots 1..31.
 *
 * The doorbell is rung only with interrupts off, after looking that this kernel's list is the
 * one in the controller and running, that the slot is free, and that the loader is not taking
 * the controller back (it says so in its page, then waits before it does).
 *
 * The list and the command descriptors are mapped here without caching (nothing of them is ever
 * in a cache line of this kernel's to be written back over what the controller writes); the data
 * buffers are this kernel's memory, cleaned and invalidated around every read.
 *
 * (core8 stage 2, 2026-12-18) Writes, in windows and nowhere else. board/ufs.c may give this file, once per run, a table
 * of windows -- a logical unit and a range of its 4096-byte blocks each (ufshc_windows_set: sorted, no two overlapping,
 * none on a well-known unit, every one below 2^32 blocks; a second table is refused) -- and turn writes on
 * (ufshc_writes_enable). Only then does the whitelist let WRITE(10)/WRITE(16) through (data to the device, the W flag and
 * not the R flag, no CDB bit but FUA, the UPIU's length the CDB's) and SYNCHRONIZE CACHE(10) of a whole unit that has a
 * window (no IMMED, no range): a write whose blocks are not all inside one window is refused like any other command not on
 * the list, at ufshc_write() before anything is sent, and again in hc_place() for every command put in a slot. Nothing
 * else changes: no UNMAP, WRITE SAME, FORMAT, query or task management, ever. board/ufs.c gives the table the DSU image's
 * blocks past what the build writes (the /private/var store, read through the same strict extents as stage 1) -- only with
 * ufs_nwr=1 -- and the UFS log window (ufs_klog=1); with neither, there is no table, and this file writes nothing.
 *
 * ufshc_own(true): this kernel's list stays in for the rest of the run (no switch out for a write, no way back to the
 * loader's mailbox but the end of the run itself, hakios_ufs_quiesce) -- what a run on all eight cores needs, where nobody
 * is left on core 0 to serve the mailbox.
 *
 * Before this file's buffers are used on a UFSHCI 4.x host (ufs_hci4=1), the SMMU's mapping of the controller's stream
 * is looked at, read only (hc_smmu_check): the stream must bypass translation, or its context bank translate this
 * kernel's buffers and the loader's area one to one. (On SM8550 a kernel buffer the stream's tables did not map reset the
 * phone at the first command: blu-sharky's ShengUfs notes, BSD-2-Clause; facts only, no code of theirs here.)
 */
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/thread.h>
#include <os/atomic_private.h>
#include <libkern/libkern.h>
#include <stdarg.h>
#include <mach/mach_types.h>
#include <mach/vm_param.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include <sys/param.h>
#include <sys/proc.h>
#include <sys/systm.h>
#include <sys/sysctl.h>
#include <vm/vm_kern.h>
#include <vm/vm_kern_xnu.h>  /* xnu-12377: the KMA flags and kmem_alloc moved to the internal header */
#include <vm/memory_types.h>
#include "kernel.h"
#include "cache.h"
#include "mmio.h"
#include "ufshc.h"
#include "log.h"

extern boolean_t pmap_valid_address(uint64_t addr);
extern boolean_t ml_set_interrupts_enabled(boolean_t enable);

#define UFSHC_PHYS          (hc_at)             /* where the loader says the controller is (its SoC file's platform { } ufs) */
#define UFSHC_SIZE          0x3000

/* UFSHCI registers (JESD223). 0x38..0x48, the UIC error codes, clear when read: never read here. */
#define UFSHC_CAP           0x00
#define UFSHC_VER           0x08
#define UFSHC_HCDDID        0x10
#define UFSHC_HCPMID        0x14
#define UFSHC_AHIT          0x18
#define UFSHC_IS            0x20
#define UFSHC_IE            0x24
#define UFSHC_HCS           0x30
#define UFSHC_HCE           0x34
#define UFSHC_UTRIACR       0x4c
#define UFSHC_UTRLBA        0x50
#define UFSHC_UTRLBAU       0x54
#define UFSHC_UTRLDBR       0x58
#define UFSHC_UTRLCLR       0x5c
#define UFSHC_UTRLRSR       0x60
#define UFSHC_UTRLCNR       0x64
#define UFSHC_UTMRLBA       0x70
#define UFSHC_UTMRLBAU      0x74
#define UFSHC_UTMRLDBR      0x78
#define UFSHC_UTMRLRSR      0x80
/*
 * (core8, 2026-12-18) UFSHCI 4.x (JESD223E): the host's configuration register, whose bit 0 selects the multi-circular-
 * queue mode; clear, the controller runs the legacy single-doorbell transfer list this file drives, as UFSHCI 3.x did.
 * Only read here, and only on a 4.x host with ufs_hci4=1 (SM8850's is 4.0: VER 00000400, CAP d5c7031f on popsicle).
 */
#define UFSHC_MEM_CFG       0x300
#define MEM_CFG_MCQ         (1u << 0)

#define CAP_NUTRS(c)        (((c) & 0x1f) + 1)
#define CAP_64AS            (1u << 24)
#define CAP_AH8             (1u << 23)
#define UFSHC_QCOM_H8_IN    0x2700
#define UFSHC_QCOM_H8_OUT   0x270c
#define AHIT_TIMER          0x3ffu
#define AHIT_SCALE_SHIFT    10
#define IS_HIBERNATE        ((1u << 5) | (1u << 6))         /* UHXS, UHES */
#define HCS_DP              (1u << 0)
#define HCS_UTRLRDY         (1u << 1)
#define IS_FATAL            ((1u << 2) | (1u << 11) | (1u << 12) | (1u << 16) | (1u << 17))  /* UE, DFES, UTPES, HCFES, SBFES */

/* the request descriptor's first word: command type, data direction */
#define UTRD_CT_MASK        0xf0000000u
#define UTRD_CT_UFS         (1u << 28)
#define UTRD_DD_MASK        (3u << 25)
#define UTRD_DD_NONE        (0u << 25)
#define UTRD_DD_OUT         (1u << 25)          /* host to device: never */
#define UTRD_DD_IN          (2u << 25)
#define OCS_SUCCESS         0x0
#define OCS_INVALID         0xf

#define UPIU_COMMAND        0x01
#define UPIU_RESPONSE       0x21
#define UPIU_FLAG_UNDERFLOW 0x20                /* the response's flags (byte 1): fewer bytes moved than expected */
#define UPIU_FLAG_OVERFLOW  0x40                /* ... more than expected */
#define UPIU_FLAG_READ      0x40
#define UPIU_FLAG_WRITE     0x20
#define LUN_WELL_KNOWN      0x80

#define SLOTS               32                  /* this kernel's list */
#define SLOT_PROOF          0
#define UCD_RESPONSE        512
#define UCD_PRDT            1024
#define PRD_MAX             (256u << 10)        /* the most one table entry describes */
#define SLOT_BUFFER_DEFAULT (256u << 10)
#define BLOCK               4096u               /* the logical block size of every unit here */

#define TIMEOUT_MS          10000

/* (core8 stage 2) the operations writes may use, inside windows only */
#define OP_WRITE_10         0x2a
#define OP_WRITE_16         0x8a
#define OP_SYNC_CACHE_10    0x35
#define CDB_FUA             0x08                /* WRITE(10)/(16) byte 1: force unit access */
#define HC_WINDOWS_MAX      8192

struct hc_cmd {
	uint8_t upiu[32];
	uint32_t dw0;
};

struct hc_slot {
	uint32_t number;                        /* in this kernel's list */
	volatile uint32_t *utrd;                /* its descriptor (the loader's memory, not cached here) */
	volatile uint32_t *ucd;                 /* its command descriptor (likewise) */
	uint64_t ucd_pa;
	uint8_t *data;                          /* this kernel's memory, cached */
	uint64_t data_pa;
};

static uint64_t hc_at;                          /* where the controller is, as the loader said */
static vm_offset_t hc;                          /* the registers */
static struct ufshc_loader hc_loader;
static uint32_t hc_list_lo, hc_list_hi;         /* this kernel's list's address */
static volatile uint32_t *hc_uefi_list;         /* UEFI's list, not cached here, only read */
static uint64_t hc_uefi_map_pa, hc_uefi_map_size;
static vm_offset_t hc_uefi_map_va;
static bool hc_clean;                           /* (core8) ufs_hci4=1: what the coherent controller may find in a cache is cleaned out */
static struct hc_slot hc_slots[SLOTS];
static uint32_t hc_nslots;                      /* slots 1..hc_nslots carry reads */
static uint32_t hc_free;                        /* bit i: hc_slots[i] free */
static uint32_t hc_retired;                     /* slots cleared without an abort: the device may yet finish their commands,
                                                 * and an answer with their tag would be taken for a new one's -- never used again */
static bool hc_proven;                          /* reads may be rung: slot 0's proof came back since the list went in (or the
                                                 * caller asked for none) */
static bool hc_lost;                            /* this kernel's list was not seen to go back: it may still be in the controller,
                                                 * and UEFI's driver is not to be asked for anything (ufshc_list_in) */
static uint32_t hc_slot_buffer = SLOT_BUFFER_DEFAULT;
static uint32_t hc_lun_mask = 1;                /* the logical units reads may go to: LUN 0 */
static bool hc_usable;
static uint32_t hc_leave;                       /* ufs_native_leave=1 (a test): the list left in at the end, for the loader */
static volatile bool hc_in, hc_closed, hc_dead;
static uint32_t hc_is_in, hc_cnr_in;            /* IS and UTRLCNR when this kernel's list went in */
static uint64_t hc_requests, hc_errors, hc_bytes, hc_wait_us, hc_refused, hc_most_in_flight, hc_proofs;
static uint64_t hc_switch_in_count, hc_switch_out_count;
static uint32_t hc_in_flight;
/* where the time goes: doorbell reads while waiting, waits for a free slot, taking hc_lock, how many in flight */
static uint64_t hc_polls, hc_slot_waits, hc_slot_wait_ticks, hc_lock_ticks, hc_flight_hist[6];
/* (core8 stage 2) the windows writes may go to, set once; writes on; the list kept in for good */
static struct ufshc_window *hc_win;
static uint32_t hc_win_n;
static bool hc_win_sealed, hc_writes_on, hc_own;
static volatile bool hc_sleeps_idle;            /* the link hibernates by itself when idle (hc_sleep_start) */
static uint32_t hc_sleep_reg, hc_sleep_is;      /* AHIT as written; IS's hibernate bits that were there before */
static uint64_t hc_sleep_errors;
static uint64_t hc_writes, hc_write_bytes, hc_write_errors, hc_write_refused, hc_syncs;
static uint32_t hc_smmu_skip;                   /* ufs_smmu=0: the SMMU not looked at (only with the owner's OK) */
static uint32_t hc_sid = 0x60;                  /* ufs_sid=: the controller's stream (SM8550/SM8650's; SM8850's assumed) */
static uint64_t hc_smmu_pa = 0x15000000;        /* ufs_smmu_pa=: apps_smmu (pcie.c's SMMU_PHYS) */

static LCK_GRP_DECLARE(hc_lck_grp, "hakios-ufshc");
static LCK_MTX_DECLARE(hc_lock, &hc_lck_grp);

SYSCTL_DECL(_kern_hakios);
SYSCTL_QUAD(_kern_hakios, OID_AUTO, ufs_native_requests, CTLFLAG_RD | CTLFLAG_LOCKED, &hc_requests,
    "reads this kernel's own UFS driver has had answered");
SYSCTL_QUAD(_kern_hakios, OID_AUTO, ufs_native_errors, CTLFLAG_RD | CTLFLAG_LOCKED, &hc_errors,
    "reads of this kernel's own UFS driver that failed");
SYSCTL_QUAD(_kern_hakios, OID_AUTO, ufs_native_bytes, CTLFLAG_RD | CTLFLAG_LOCKED, &hc_bytes,
    "bytes this kernel's own UFS driver has read");
SYSCTL_QUAD(_kern_hakios, OID_AUTO, ufs_native_wait_us, CTLFLAG_RD | CTLFLAG_LOCKED, &hc_wait_us,
    "microseconds spent waiting for the controller, summed over the reads");
SYSCTL_QUAD(_kern_hakios, OID_AUTO, ufs_native_refused, CTLFLAG_RD | CTLFLAG_LOCKED, &hc_refused,
    "commands the whitelist refused (there should never be one)");
SYSCTL_QUAD(_kern_hakios, OID_AUTO, ufs_native_most_in_flight, CTLFLAG_RD | CTLFLAG_LOCKED, &hc_most_in_flight,
    "the most reads this kernel's own UFS driver has had in flight at once");

/*
 * What this file says goes to the kernel's log, and the last lines are kept: the start of a long
 * run's log does not come back to the loader (the buffer wraps), so they are said again at the
 * end, into the loader's log directly (hakios_ufs_quiesce; printf is not for that moment).
 */
#define KEPT_LINES          64
#define LINE_BYTES          320                 /* (the longest line, the list put back, is some 260) */
static char hc_kept[KEPT_LINES][LINE_BYTES];
static uint32_t hc_kept_count;

static void
hc_say(const char *format, ...) __printflike(1, 2);
static void
hc_say(const char *format, ...)
{
	char line[LINE_BYTES];
	va_list list;

	va_start(list, format);
	vsnprintf(line, sizeof(line), format, list);
	va_end(list);
	printf("%s", line);
	strlcpy(hc_kept[hc_kept_count++ % KEPT_LINES], line, sizeof(hc_kept[0]));
}

/* the same, at the end: into the loader's log only */
static void hc_say_late(const char *format, ...) __printflike(1, 2);

static void
hc_say_late(const char *format, ...)
{
	va_list list;

	va_start(list, format);
	hakios_vsay(false, format, list);
	va_end(list);
}

/* (through mmio.h: a test of the driver puts a model of the controller behind them, which sees a doorbell's write as one) */
static inline uint32_t
hc_read(uint32_t reg)
{
	return rd(hc + reg);
}

static inline void
hc_write(uint32_t reg, uint32_t value)
{
	hakios_barrier();
	wr(hc + reg, value);
	hakios_barrier();
}

static uint64_t
hc_us_since(uint64_t start)
{
	uint64_t ns;

	absolutetime_to_nanoseconds(mach_absolute_time() - start, &ns);
	return ns / 1000;
}

/* ---- (core8 stage 2) the windows writes may go to ---- */

static int
hc_window_order(const void *a, const void *b)
{
	const struct ufshc_window *x = a, *y = b;

	if (x->lun != y->lun) {
		return x->lun < y->lun ? -1 : 1;
	}
	return x->first < y->first ? -1 : x->first > y->first ? 1 : 0;
}

/* the table sorted by unit, then first block (a shell sort: the kernel exports no qsort to drivers; a few thousand at most) */
static void
hc_windows_sort(struct ufshc_window *w, uint32_t n)
{
	for (uint32_t gap = n / 2; gap > 0; gap /= 2) {
		for (uint32_t i = gap; i < n; i++) {
			struct ufshc_window t = w[i];
			uint32_t j = i;

			for (; j >= gap && hc_window_order(&w[j - gap], &t) > 0; j -= gap) {
				w[j] = w[j - gap];
			}
			w[j] = t;
		}
	}
}

/* blocks [lba, lba + blocks) of unit lun all inside one window of the (sorted) table */
static bool
hc_window_has(const struct ufshc_window *w, uint32_t n, uint8_t lun, uint64_t lba, uint64_t blocks)
{
	uint32_t lo = 0, hi = n;

	if (w == NULL || n == 0 || blocks == 0) {
		return false;
	}
	/* the last window at or before (lun, lba) */
	while (hi - lo > 1) {
		uint32_t mid = lo + (hi - lo) / 2;

		if (w[mid].lun < lun || (w[mid].lun == lun && w[mid].first <= lba)) {
			lo = mid;
		} else {
			hi = mid;
		}
	}
	return w[lo].lun == lun && lba >= w[lo].first && lba - w[lo].first < w[lo].blocks &&
	       blocks <= w[lo].blocks - (lba - w[lo].first);
}

static bool
hc_window_on_unit(const struct ufshc_window *w, uint32_t n, uint8_t lun)
{
	for (uint32_t i = 0; w != NULL && i < n; i++) {
		if (w[i].lun == lun) {
			return true;
		}
	}
	return false;
}

/* why a table of windows is not one to take, or NULL; sorts it */
static const char *
hc_windows_wrong(struct ufshc_window *w, uint32_t n)
{
	if (n == 0 || n > HC_WINDOWS_MAX) {
		return "no window, or more than are taken";
	}
	hc_windows_sort(w, n);
	for (uint32_t i = 0; i < n; i++) {
		if (w[i].lun >= 8) {
			return "a window on a well-known unit, or past unit 7";
		}
		if (w[i].blocks == 0 || w[i].first > 0xffffffffULL || w[i].blocks > 0x100000000ULL - w[i].first) {
			return "a window of no blocks, or past what WRITE(10) reaches";
		}
		if (i > 0 && w[i - 1].lun == w[i].lun && w[i - 1].first + w[i - 1].blocks > w[i].first) {
			return "two windows overlap";
		}
	}
	return NULL;
}

/*
 * The run's windows, once: sorted, checked, kept. 0, or EBUSY (a table was given already), EINVAL (not one to take), ENOMEM.
 * Writes are still off until ufshc_writes_enable(true).
 */
int
ufshc_windows_set(const struct ufshc_window *w, uint32_t n)
{
	struct ufshc_window *copy;
	const char *why;

	if (hc_win_sealed) {
		hc_say("ufs: native: a second table of write windows: refused\n");
		return EBUSY;
	}
	if (w == NULL || n == 0 || n > HC_WINDOWS_MAX) {
		hc_say("ufs: native: write windows: %u is no number of windows to take\n", n);
		return EINVAL;
	}
	copy = kalloc_data(n * sizeof(*copy), Z_WAITOK);
	if (copy == NULL) {
		return ENOMEM;
	}
	memcpy(copy, w, n * sizeof(*copy));
	why = hc_windows_wrong(copy, n);
	if (why != NULL) {
		hc_say("ufs: native: write windows refused: %s\n", why);
		kfree_data(copy, n * sizeof(*copy));
		return EINVAL;
	}
	lck_mtx_lock(&hc_lock);
	hc_win = copy;
	hc_win_n = n;
	hc_win_sealed = true;
	lck_mtx_unlock(&hc_lock);
	{
		uint64_t blocks = 0;

		for (uint32_t i = 0; i < n; i++) {
			blocks += copy[i].blocks;
		}
		hc_say("ufs: native: %u write windows, %llu blocks (%llu MB), set for the run: nothing outside them is ever written\n",
		    n, blocks, blocks * BLOCK >> 20);
	}
	return 0;
}

void
ufshc_writes_enable(bool on)
{
	lck_mtx_lock(&hc_lock);
	hc_writes_on = on && hc_win_sealed;
	lck_mtx_unlock(&hc_lock);
}

/* ---- the whitelist: the one check every command passes before it goes into a slot ---- */

/* (core8) a write's or a cache flush's own checks: the windows ws (NULL: no write at all) */
static const char *
hc_refusal_write(const uint8_t *upiu, uint32_t dd, uint64_t expected, const struct ufshc_window *ws, uint32_t wn)
{
	const uint8_t *cdb = upiu + 16;
	uint8_t lun = upiu[2];
	uint64_t lba, blocks;

	if (ws == NULL || wn == 0) {
		return "a write, and no window to write in";
	}
	if (cdb[0] == OP_SYNC_CACHE_10) {
		if (dd != UTRD_DD_NONE || expected != 0 || (upiu[1] & (UPIU_FLAG_READ | UPIU_FLAG_WRITE)) != 0) {
			return "SYNCHRONIZE CACHE with data";
		}
		if (cdb[1] != 0 || cdb[2] | cdb[3] | cdb[4] | cdb[5] | cdb[6] | cdb[7] | cdb[8] | cdb[9]) {
			return "SYNCHRONIZE CACHE of a range, or IMMED";
		}
		return hc_window_on_unit(ws, wn, lun) ? NULL : "SYNCHRONIZE CACHE of a unit without a window";
	}
	if (dd != UTRD_DD_OUT || (upiu[1] & UPIU_FLAG_WRITE) == 0 || (upiu[1] & UPIU_FLAG_READ) != 0) {
		return "a write without data to the device, or with the R flag";
	}
	if ((cdb[1] & ~CDB_FUA) != 0) {
		return "a write with a CDB bit other than FUA";
	}
	if (cdb[0] == OP_WRITE_10) {
		if (cdb[6] != 0 || cdb[9] != 0) {
			return "a WRITE(10) with a group or control byte";
		}
		lba = (uint64_t)cdb[2] << 24 | (uint64_t)cdb[3] << 16 | (uint64_t)cdb[4] << 8 | cdb[5];
		blocks = (uint64_t)cdb[7] << 8 | cdb[8];
	} else {
		if (cdb[14] != 0 || cdb[15] != 0) {
			return "a WRITE(16) with a group or control byte";
		}
		lba = 0;
		for (int i = 2; i < 10; i++) {
			lba = lba << 8 | cdb[i];
		}
		blocks = (uint64_t)cdb[10] << 24 | (uint64_t)cdb[11] << 16 | (uint64_t)cdb[12] << 8 | cdb[13];
	}
	if (blocks == 0 || expected != blocks * BLOCK) {
		return "a write whose length is not what the UPIU expects";
	}
	return hc_window_has(ws, wn, lun, lba, blocks) ? NULL : "a write not inside one window";
}

static const char *
hc_refusal_w(const uint8_t *upiu, uint32_t dw0, uint32_t lun_mask, bool any_command_type, const struct ufshc_window *ws,
    uint32_t wn)
{
	const uint8_t *cdb = upiu + 16;
	uint32_t dd = dw0 & UTRD_DD_MASK;
	uint64_t expected = (uint64_t)upiu[12] << 24 | (uint64_t)upiu[13] << 16 | (uint64_t)upiu[14] << 8 | upiu[15];
	uint8_t lun = upiu[2];
	bool write = (upiu[0] & 0x3f) == UPIU_COMMAND && (cdb[0] == OP_WRITE_10 || cdb[0] == OP_WRITE_16 || cdb[0] == OP_SYNC_CACHE_10);

	/* the data direction: from the device, or none -- to it only for a write the windows take (below) */
	if (dd == UTRD_DD_MASK || (dd == UTRD_DD_OUT && (!write || ws == NULL || wn == 0))) {
		return "data from host to device";
	}
	if (!any_command_type && (dw0 & UTRD_CT_MASK) != UTRD_CT_UFS) {
		return "not a UFS storage command type";
	}
	/* a SCSI command, and its flags: never W but for a write */
	if ((upiu[0] & 0x3f) != UPIU_COMMAND) {
		return "not a SCSI command (a query, task management, NOP, ...)";
	}
	if ((upiu[1] & UPIU_FLAG_WRITE) && !write) {
		return "the W flag";
	}
	if (upiu[4] & 0x0f) {
		return "not the SCSI command set";
	}
	if (write) {
		if (lun & LUN_WELL_KNOWN) {
			return "a well-known logical unit";
		}
		if (lun >= 8 || (lun_mask & (1u << lun)) == 0) {
			return "a logical unit reads do not go to now";
		}
		return hc_refusal_write(upiu, dd, expected, ws, wn);
	}
	/* a normal logical unit, and one reads may go to now */
	if (lun & LUN_WELL_KNOWN) {
		return "a well-known logical unit";
	}
	if (lun >= 8 || (lun_mask & (1u << lun)) == 0) {
		return "a logical unit reads do not go to now";
	}
	/* the operation */
	switch (cdb[0]) {
	case 0x28:      /* READ(10) */
	case 0x88: {    /* READ(16) */
		uint64_t blocks = cdb[0] == 0x28 ? ((uint64_t)cdb[7] << 8 | cdb[8]) :
		    ((uint64_t)cdb[10] << 24 | (uint64_t)cdb[11] << 16 | (uint64_t)cdb[12] << 8 | cdb[13]);

		if (dd != UTRD_DD_IN || (upiu[1] & UPIU_FLAG_READ) == 0) {
			return "a read without data from the device";
		}
		if (blocks == 0 || expected != blocks * BLOCK) {
			return "a read whose length is not what the UPIU expects";
		}
		return NULL;
	}
	case 0x00:      /* TEST UNIT READY */
		return dd == UTRD_DD_NONE && expected == 0 && (upiu[1] & UPIU_FLAG_READ) == 0 ? NULL :
		       "TEST UNIT READY with data";
	case 0x03:      /* REQUEST SENSE */
	case 0x12:      /* INQUIRY */
	case 0x25:      /* READ CAPACITY(10) */
		return NULL;
	case 0x9e:      /* SERVICE ACTION IN(16): READ CAPACITY(16) only */
		return (cdb[1] & 0x1f) == 0x10 ? NULL : "a SERVICE ACTION IN other than READ CAPACITY(16)";
	default:
		return "a SCSI operation not on the list";
	}
}

/* the whitelist as it was: no window, so no write of any kind */
static const char *
hc_refusal(const uint8_t *upiu, uint32_t dw0, uint32_t lun_mask, bool any_command_type)
{
	return hc_refusal_w(upiu, dw0, lun_mask, any_command_type, NULL, 0);
}

static bool
ufshc_permitted(const uint8_t *upiu, uint32_t dw0)
{
	/* the run's windows only while writes are on; else none, and every write is refused as it always was */
	const char *why = hc_refusal_w(upiu, dw0, hc_lun_mask, false, hc_writes_on ? hc_win : NULL, hc_writes_on ? hc_win_n : 0);

	if (why == NULL) {
		return true;
	}
	hc_refused++;
	hc_say("ufs: native: REFUSED (%s): UPIU %02x %02x %02x %02x, CDB %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x, "
	    "descriptor %08x; it goes into no slot\n", why, upiu[0], upiu[1], upiu[2], upiu[3], upiu[16], upiu[17], upiu[18],
	    upiu[19], upiu[20], upiu[21], upiu[22], upiu[23], upiu[24], upiu[25], dw0);
	return false;
}

static void
hc_make_read(struct hc_cmd *c, uint8_t lun, uint8_t tag, uint32_t lba, uint32_t blocks)
{
	uint32_t bytes = blocks * BLOCK;

	bzero(c, sizeof(*c));
	c->upiu[0] = UPIU_COMMAND;
	c->upiu[1] = UPIU_FLAG_READ;            /* simple task attribute */
	c->upiu[2] = lun;
	c->upiu[3] = tag;
	c->upiu[12] = (uint8_t)(bytes >> 24);
	c->upiu[13] = (uint8_t)(bytes >> 16);
	c->upiu[14] = (uint8_t)(bytes >> 8);
	c->upiu[15] = (uint8_t)bytes;
	c->upiu[16] = 0x28;                     /* READ(10) */
	c->upiu[18] = (uint8_t)(lba >> 24);
	c->upiu[19] = (uint8_t)(lba >> 16);
	c->upiu[20] = (uint8_t)(lba >> 8);
	c->upiu[21] = (uint8_t)lba;
	c->upiu[23] = (uint8_t)(blocks >> 8);
	c->upiu[24] = (uint8_t)blocks;
	c->dw0 = UTRD_CT_UFS | UTRD_DD_IN;      /* no interrupt, no inline encryption */
}

static void
hc_make_tur(struct hc_cmd *c, uint8_t lun, uint8_t tag)
{
	bzero(c, sizeof(*c));
	c->upiu[0] = UPIU_COMMAND;
	c->upiu[2] = lun;
	c->upiu[3] = tag;
	c->upiu[16] = 0x00;                     /* TEST UNIT READY */
	c->dw0 = UTRD_CT_UFS | UTRD_DD_NONE;
}

/* (core8) WRITE(10), force unit access: the blocks are on the medium when it is answered */
static void
hc_make_write(struct hc_cmd *c, uint8_t lun, uint8_t tag, uint32_t lba, uint32_t blocks)
{
	uint32_t bytes = blocks * BLOCK;

	bzero(c, sizeof(*c));
	c->upiu[0] = UPIU_COMMAND;
	c->upiu[1] = UPIU_FLAG_WRITE;           /* simple task attribute */
	c->upiu[2] = lun;
	c->upiu[3] = tag;
	c->upiu[12] = (uint8_t)(bytes >> 24);
	c->upiu[13] = (uint8_t)(bytes >> 16);
	c->upiu[14] = (uint8_t)(bytes >> 8);
	c->upiu[15] = (uint8_t)bytes;
	c->upiu[16] = OP_WRITE_10;
	c->upiu[17] = CDB_FUA;
	c->upiu[18] = (uint8_t)(lba >> 24);
	c->upiu[19] = (uint8_t)(lba >> 16);
	c->upiu[20] = (uint8_t)(lba >> 8);
	c->upiu[21] = (uint8_t)lba;
	c->upiu[23] = (uint8_t)(blocks >> 8);
	c->upiu[24] = (uint8_t)blocks;
	c->dw0 = UTRD_CT_UFS | UTRD_DD_OUT;
}

/* (core8) SYNCHRONIZE CACHE(10) of the whole unit */
static void
hc_make_sync(struct hc_cmd *c, uint8_t lun, uint8_t tag)
{
	bzero(c, sizeof(*c));
	c->upiu[0] = UPIU_COMMAND;
	c->upiu[2] = lun;
	c->upiu[3] = tag;
	c->upiu[16] = OP_SYNC_CACHE_10;
	c->dw0 = UTRD_CT_UFS | UTRD_DD_NONE;
}

/*
 * (core8) Whether a write of blocks [lba, lba + blocks) of unit lun would be sent, against the windows w (n of them, sorted:
 * ufshc_windows_check sorts a copy): 0, or EPERM. Pure: what ufshc_write() would make, a slot's buffer at a time, put
 * through the whitelist; nothing touches the controller. board/ufs.c's dry run (ufs_nw=1) asks it of every write the loader
 * makes, with the windows a ufs_nwr=1 run would have.
 */
int
ufshc_write_check(const struct ufshc_window *w, uint32_t n, uint8_t lun, uint64_t lba, uint64_t blocks)
{
	uint64_t per = hc_slot_buffer / BLOCK;
	uint32_t mask = hc_lun_mask;

	if (blocks == 0 || !hc_window_has(w, n, lun, lba, blocks)) {
		return EPERM;
	}
	while (blocks > 0) {
		uint64_t k = blocks > per ? per : blocks;
		struct hc_cmd c;

		hc_make_write(&c, lun, 1, (uint32_t)lba, (uint32_t)k);
		if (hc_refusal_w(c.upiu, c.dw0, mask, false, w, n) != NULL) {
			return EPERM;
		}
		lba += k;
		blocks -= k;
	}
	{
		struct hc_cmd c;

		hc_make_sync(&c, lun, 1);
		return hc_refusal_w(c.upiu, c.dw0, mask, false, w, n) == NULL ? 0 : EPERM;
	}
}

/* (core8) a table of windows sorted and checked into out (n of them), as ufshc_windows_set would take it: NULL, or why not */
const char *
ufshc_windows_check(struct ufshc_window *w, uint32_t n)
{
	return hc_windows_wrong(w, n);
}

/*
 * The whitelist tried on commands made up here and never sent: those that must be refused,
 * and those that must pass. Pure bytes; nothing touches the controller.
 */
static bool
hc_whitelist_selftest(void)
{
	static const struct {
		uint8_t type, flags, lun, op, cdb1;
		uint16_t blocks;                /* the CDB's length (READ(10)/(16)) */
		uint32_t expected;              /* the UPIU's */
		uint32_t dd;
		bool pass;
		const char *what;
	} cases[] = {
		{ UPIU_COMMAND, UPIU_FLAG_READ, 0, 0x28, 0, 1, 4096, UTRD_DD_IN, true, "READ(10) of LUN 0" },
		{ UPIU_COMMAND, UPIU_FLAG_READ, 0, 0x88, 0, 1, 4096, UTRD_DD_IN, true, "READ(16) of LUN 0" },
		{ UPIU_COMMAND, 0, 0, 0x00, 0, 0, 0, UTRD_DD_NONE, true, "TEST UNIT READY of LUN 0" },
		{ UPIU_COMMAND, UPIU_FLAG_READ, 0, 0x25, 0, 0, 8, UTRD_DD_IN, true, "READ CAPACITY(10)" },
		{ UPIU_COMMAND, UPIU_FLAG_WRITE, 0, 0x2a, 0, 1, 4096, UTRD_DD_OUT, false, "WRITE(10)" },
		{ UPIU_COMMAND, UPIU_FLAG_WRITE, 0, 0x8a, 0, 1, 4096, UTRD_DD_OUT, false, "WRITE(16)" },
		{ UPIU_COMMAND, UPIU_FLAG_READ, 0, 0x2a, 0, 1, 4096, UTRD_DD_IN, false, "WRITE(10) dressed as a read" },
		{ UPIU_COMMAND, 0, 0, 0x2a, 0, 0, 0, UTRD_DD_NONE, false, "WRITE(10) with no data" },
		{ UPIU_COMMAND, UPIU_FLAG_WRITE, 0, 0x42, 0, 0, 24, UTRD_DD_OUT, false, "UNMAP" },
		{ UPIU_COMMAND, 0, 0, 0x42, 0, 0, 0, UTRD_DD_NONE, false, "UNMAP with no data" },
		{ UPIU_COMMAND, UPIU_FLAG_READ, 0, 0x28, 0, 1, 4096, UTRD_DD_OUT, false, "READ(10) with data host to device" },
		{ UPIU_COMMAND, UPIU_FLAG_READ, 0, 0x28, 0, 1, 4096, UTRD_DD_MASK, false, "READ(10) with direction 3" },
		{ UPIU_COMMAND, UPIU_FLAG_READ | UPIU_FLAG_WRITE, 0, 0x28, 0, 1, 4096, UTRD_DD_IN, false, "READ(10) with the W flag" },
		{ UPIU_COMMAND, UPIU_FLAG_WRITE, 0, 0x28, 0, 1, 4096, UTRD_DD_IN, false, "READ(10) with only the W flag" },
		{ UPIU_COMMAND, UPIU_FLAG_READ, 0, 0x28, 0, 1, 8192, UTRD_DD_IN, false, "READ(10) of a length other than expected" },
		{ UPIU_COMMAND, UPIU_FLAG_READ, 0xc4, 0x28, 0, 1, 4096, UTRD_DD_IN, false, "READ(10) of the RPMB unit" },
		{ UPIU_COMMAND, UPIU_FLAG_READ, 0xb0, 0x28, 0, 1, 4096, UTRD_DD_IN, false, "READ(10) of the BOOT unit" },
		{ UPIU_COMMAND, UPIU_FLAG_READ, 0xd0, 0x28, 0, 1, 4096, UTRD_DD_IN, false, "READ(10) of the device unit" },
		{ UPIU_COMMAND, UPIU_FLAG_READ, 0x81, 0x28, 0, 1, 4096, UTRD_DD_IN, false, "READ(10) of REPORT LUNS" },
		{ UPIU_COMMAND, UPIU_FLAG_READ, 3, 0x28, 0, 1, 4096, UTRD_DD_IN, false, "READ(10) of LUN 3 (not allowed now)" },
		{ UPIU_COMMAND, 0, 0, 0x04, 0, 0, 0, UTRD_DD_NONE, false, "FORMAT UNIT" },
		{ UPIU_COMMAND, 0, 0, 0x1b, 0, 0, 0, UTRD_DD_NONE, false, "START STOP UNIT" },
		{ UPIU_COMMAND, 0, 0, 0x35, 0, 0, 0, UTRD_DD_NONE, false, "SYNCHRONIZE CACHE(10)" },
		{ UPIU_COMMAND, UPIU_FLAG_WRITE, 0, 0x3b, 0, 0, 4096, UTRD_DD_OUT, false, "WRITE BUFFER" },
		{ UPIU_COMMAND, UPIU_FLAG_WRITE, 0, 0xb5, 0, 0, 512, UTRD_DD_OUT, false, "SECURITY PROTOCOL OUT" },
		{ UPIU_COMMAND, UPIU_FLAG_READ, 0, 0xa2, 0, 0, 512, UTRD_DD_IN, false, "SECURITY PROTOCOL IN" },
		{ UPIU_COMMAND, UPIU_FLAG_WRITE, 0, 0x15, 0, 0, 24, UTRD_DD_OUT, false, "MODE SELECT" },
		{ UPIU_COMMAND, UPIU_FLAG_READ, 0, 0x9e, 0x11, 0, 32, UTRD_DD_IN, false, "SERVICE ACTION IN 0x11" },
		{ UPIU_COMMAND, 0, 0, 0x00, 0, 0, 0, UTRD_DD_IN, false, "TEST UNIT READY with data in" },
		{ 0x16, 0, 0, 0, 0, 0, 0, UTRD_DD_NONE, false, "a QUERY REQUEST" },
		{ 0x04, 0, 0, 0, 0, 0, 0, UTRD_DD_NONE, false, "TASK MANAGEMENT" },
		{ 0x00, 0, 0, 0, 0, 0, 0, UTRD_DD_NONE, false, "NOP OUT" },
	};
	bool right = true;

	for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
		uint8_t upiu[32] = { 0 };
		bool passed;

		upiu[0] = cases[i].type;
		upiu[1] = cases[i].flags;
		upiu[2] = cases[i].lun;
		upiu[12] = (uint8_t)(cases[i].expected >> 24);
		upiu[13] = (uint8_t)(cases[i].expected >> 16);
		upiu[14] = (uint8_t)(cases[i].expected >> 8);
		upiu[15] = (uint8_t)cases[i].expected;
		upiu[16] = cases[i].op;
		upiu[17] = cases[i].cdb1;
		if (cases[i].op == 0x88) {
			upiu[16 + 12] = (uint8_t)(cases[i].blocks >> 8);
			upiu[16 + 13] = (uint8_t)cases[i].blocks;
		} else {
			upiu[16 + 7] = (uint8_t)(cases[i].blocks >> 8);
			upiu[16 + 8] = (uint8_t)cases[i].blocks;
		}
		passed = hc_refusal(upiu, UTRD_CT_UFS | cases[i].dd, 1u << 0, false) == NULL;
		if (passed != cases[i].pass) {
			hc_say("ufs: native: the whitelist %s %s\n", passed ? "LETS THROUGH" : "refuses", cases[i].what);
			right = false;
		}
	}
	/* and what this file makes */
	{
		struct hc_cmd c;

		hc_make_read(&c, 0, 1, 12345, 64);
		right &= hc_refusal(c.upiu, c.dw0, 1u << 0, false) == NULL;
		hc_make_read(&c, 2, 1, 12345, 64);
		right &= hc_refusal(c.upiu, c.dw0, 1u << 0, false) != NULL;
		hc_make_tur(&c, 0, 0);
		right &= hc_refusal(c.upiu, c.dw0, 1u << 0, false) == NULL;
	}
	/*
	 * (core8) writes: with no window none passes (above, and here what this file makes); with a window of unit 0's blocks
	 * 1000..1999 and one of unit 4's 50..57, only what lies inside one of them, and the cache flush of a unit that has one
	 */
	{
		static const struct ufshc_window w[] = { { 0, 1000, 1000 }, { 4, 50, 8 } };
		struct hc_cmd c;
		bool wright;
		unsigned step = 0, bad = 0;
#define HC_W(e) do { step++; if (!(e) && bad == 0) { bad = step; } } while (0)

		hc_make_write(&c, 0, 1, 1000, 64);
		HC_W(hc_refusal(c.upiu, c.dw0, 0x11, false) != NULL);                   /* no window given */
		HC_W(hc_refusal_w(c.upiu, c.dw0, 0x11, false, w, 2) == NULL);           /* inside */
		hc_make_write(&c, 0, 1, 1999, 1);
		HC_W(hc_refusal_w(c.upiu, c.dw0, 0x11, false, w, 2) == NULL);           /* its last block */
		hc_make_write(&c, 0, 1, 1999, 2);
		HC_W(hc_refusal_w(c.upiu, c.dw0, 0x11, false, w, 2) != NULL);           /* one past its end */
		hc_make_write(&c, 0, 1, 999, 1);
		HC_W(hc_refusal_w(c.upiu, c.dw0, 0x11, false, w, 2) != NULL);           /* one before it */
		hc_make_write(&c, 4, 1, 1000, 1);
		HC_W(hc_refusal_w(c.upiu, c.dw0, 0x11, false, w, 2) != NULL);           /* unit 0's blocks on unit 4 */
		hc_make_write(&c, 4, 1, 50, 8);
		HC_W(hc_refusal_w(c.upiu, c.dw0, 0x11, false, w, 2) == NULL);           /* unit 4's window whole */
		HC_W(hc_refusal_w(c.upiu, c.dw0, 0x01, false, w, 2) != NULL);           /* a unit reads may not go to */
		hc_make_write(&c, 0, 1, 1000, 8);
		c.upiu[1] = UPIU_FLAG_WRITE | UPIU_FLAG_READ;
		HC_W(hc_refusal_w(c.upiu, c.dw0, 0x11, false, w, 2) != NULL);           /* W and R */
		hc_make_write(&c, 0, 1, 1000, 8);
		c.dw0 = UTRD_CT_UFS | UTRD_DD_IN;
		HC_W(hc_refusal_w(c.upiu, c.dw0, 0x11, false, w, 2) != NULL);           /* data from the device */
		hc_make_write(&c, 0, 1, 1000, 8);
		c.upiu[17] = CDB_FUA | 0x10;
		HC_W(hc_refusal_w(c.upiu, c.dw0, 0x11, false, w, 2) != NULL);           /* a CDB bit beside FUA */
		hc_make_write(&c, 0, 1, 1000, 8);
		c.upiu[14] ^= 0x10;                     /* (32 KB expected as 28 KB) */
		HC_W(hc_refusal_w(c.upiu, c.dw0, 0x11, false, w, 2) != NULL);           /* a length not the CDB's */
		hc_make_write(&c, 0x80 | 0, 1, 1000, 8);
		HC_W(hc_refusal_w(c.upiu, c.dw0, 0x11, false, w, 2) != NULL);           /* a well-known unit */
		hc_make_sync(&c, 0, 1);
		HC_W(hc_refusal_w(c.upiu, c.dw0, 0x11, false, w, 2) == NULL);           /* the flush of a unit with a window */
		HC_W(hc_refusal(c.upiu, c.dw0, 0x11, false) != NULL);                   /* ... not without windows */
		c.upiu[17] = 0x02;
		HC_W(hc_refusal_w(c.upiu, c.dw0, 0x11, false, w, 2) != NULL);           /* IMMED */
		hc_make_sync(&c, 0, 1);
		c.upiu[24] = 1;
		HC_W(hc_refusal_w(c.upiu, c.dw0, 0x11, false, w, 2) != NULL);           /* a range */
		hc_make_sync(&c, 1, 1);
		HC_W(hc_refusal_w(c.upiu, c.dw0, 0x13, false, w, 2) != NULL);           /* a unit with no window */
		hc_make_write(&c, 0, 1, 1000, 8);
		c.upiu[16] = 0x41;                      /* WRITE SAME(10) */
		HC_W(hc_refusal_w(c.upiu, c.dw0, 0x11, false, w, 2) != NULL);
		c.upiu[16] = 0x42;                      /* UNMAP */
		HC_W(hc_refusal_w(c.upiu, c.dw0, 0x11, false, w, 2) != NULL);
		c.upiu[16] = 0x2e;                      /* WRITE AND VERIFY(10) */
		HC_W(hc_refusal_w(c.upiu, c.dw0, 0x11, false, w, 2) != NULL);
		/* WRITE(16) inside, and past */
		hc_make_write(&c, 0, 1, 0, 8);
		memset(c.upiu + 16, 0, 16);
		c.upiu[16] = OP_WRITE_16;
		c.upiu[16 + 9] = (uint8_t)(1500 & 0xff);
		c.upiu[16 + 8] = (uint8_t)(1500 >> 8);
		c.upiu[16 + 13] = 8;
		HC_W(hc_refusal_w(c.upiu, c.dw0, 0x11, false, w, 2) == NULL);
		c.upiu[16 + 2] = 1;                     /* (block 2^56 + 1500) */
		HC_W(hc_refusal_w(c.upiu, c.dw0, 0x11, false, w, 2) != NULL);
		/* what a dry run asks */
		HC_W(ufshc_write_check(w, 2, 0, 1000, 1000) == 0 && ufshc_write_check(w, 2, 0, 1000, 1001) == EPERM &&
		    ufshc_write_check(w, 2, 4, 50, 9) == EPERM && ufshc_write_check(NULL, 0, 0, 1000, 1) == EPERM);
#undef HC_W
		wright = bad == 0;
		hc_say("ufs: native: the whitelist's writes are %s: refused without a window, and outside one; WRITE(10/16) inside one "
		    "and SYNCHRONIZE CACHE of its unit pass (a test table, never used)%s\n", wright ? "as they should be" : "WRONG",
		    wright ? "" : " -- the case that is not is said next");
		if (!wright) {
			hc_say("ufs: native: the whitelist's write case %u of %u is wrong\n", bad, step);
		}
		right &= wright;
	}
	/* (the verdict first: a line is kept to 207 characters, and the list after it is long) */
	hc_say("ufs: native: the whitelist is %s, tried on %u commands made up and never sent\n", right ? "as it should be" : "WRONG",
	    (unsigned)(sizeof(cases) / sizeof(cases[0])) + 3);
	hc_say("ufs: native:   pass: READ(10/16), TEST UNIT READY, READ CAPACITY of LUN 0; refused: WRITE(10/16), UNMAP, a READ "
	    "with data to the device or the W flag, the RPMB/BOOT/device/REPORT LUNS units, LUN 3\n");
	hc_say("ufs: native:   refused too: FORMAT, START STOP, SYNCHRONIZE CACHE, WRITE BUFFER, SECURITY PROTOCOL, MODE SELECT, "
	    "query, task management, NOP\n");
	return right;
}

/* ---- one command in one slot ---- */

static void
hc_put(volatile uint32_t *to, const void *from, uint32_t bytes)
{
	for (uint32_t i = 0; i < bytes / 4; i++) {
		uint32_t w;

		memcpy(&w, (const uint8_t *)from + 4 * i, 4);
		to[i] = w;
	}
}

/*
 * Into the slot: the command UPIU, an empty response, the PRD table for bytes of the slot's
 * buffer, the descriptor -- only a command the whitelist passes, and only if what the slot then
 * holds is the same and passes again.
 */
static int
hc_place(struct hc_slot *s, const struct hc_cmd *c, uint32_t bytes)
{
	uint32_t n = 0, back[8];

	if (!ufshc_permitted(c->upiu, c->dw0)) {
		return EPERM;
	}
	hc_put(s->ucd, c->upiu, sizeof(c->upiu));
	for (uint32_t i = sizeof(c->upiu) / 4; i < UCD_PRDT / 4; i++) {
		s->ucd[i] = 0;
	}
	for (uint32_t at = 0; at < bytes; at += PRD_MAX, n++) {
		volatile uint32_t *prd = s->ucd + (UCD_PRDT + 16 * n) / 4;
		uint64_t pa = s->data_pa + at;
		uint32_t len = bytes - at < PRD_MAX ? bytes - at : PRD_MAX;

		prd[0] = (uint32_t)pa;
		prd[1] = (uint32_t)(pa >> 32);
		prd[2] = 0;
		prd[3] = len - 1;
	}
	s->utrd[0] = c->dw0;
	s->utrd[1] = 0;
	s->utrd[2] = OCS_INVALID;
	s->utrd[3] = 0;
	s->utrd[4] = (uint32_t)s->ucd_pa;
	s->utrd[5] = (uint32_t)(s->ucd_pa >> 32);
	s->utrd[6] = ((UCD_RESPONSE / 4) << 16) | (UCD_RESPONSE / 4);   /* response: offset, length in dwords */
	s->utrd[7] = ((UCD_PRDT / 4) << 16) | n;                        /* PRD table: offset in dwords, entries */
	hakios_barrier();
	if (hc_clean) {
		/* (core8) a line of this area the loader's core read ahead would answer a coherent controller in place of memory */
		FlushPoC_DcacheRegion((vm_offset_t)s->ucd, UCD_PRDT + 16 * n);
		FlushPoC_DcacheRegion((vm_offset_t)s->utrd, 32);
	}
	for (int i = 0; i < 8; i++) {
		back[i] = s->ucd[i];
	}
	if (memcmp(back, c->upiu, sizeof(back)) != 0 || s->utrd[0] != c->dw0 ||
	    !ufshc_permitted((const uint8_t *)back, s->utrd[0])) {
		hc_say("ufs: native: slot %u does not hold what was put in it: not rung\n", s->number);
		hc_refused++;
		return EPERM;
	}
	return 0;
}

/* The doorbell: only while this kernel's list is the one in, running, and the loader not taking it back */
static int
hc_ring(struct hc_slot *s)
{
	uint32_t bit = 1u << s->number;
	boolean_t istate;
	bool ok;

	lck_mtx_lock(&hc_lock);
	istate = ml_set_interrupts_enabled(FALSE);
	ok = hc_in && (hc_proven || s->number == SLOT_PROOF) && !hc_closed && !hc_dead && *hc_loader.take_back == 0 &&
	    hc_read(UFSHC_UTRLBA) == hc_list_lo && hc_read(UFSHC_UTRLBAU) == hc_list_hi &&
	    (hc_read(UFSHC_UTRLRSR) & 1) != 0 && (hc_read(UFSHC_UTRLDBR) & bit) == 0;
	if (ok) {
		hc_write(UFSHC_UTRLDBR, bit);
	}
	ml_set_interrupts_enabled(istate);
	lck_mtx_unlock(&hc_lock);
	return ok ? 0 : ENXIO;
}

/*
 * ufs_native_hang=N (a test of the loader's side): once N reads are done, the thread that has just
 * rung a doorbell stops the kernel -- every processor spinning with interrupts off, this one
 * included -- with reads in flight and this kernel's list in. The heartbeat stops, and the
 * loader (or the watchdog) must take it from there.
 */
extern unsigned int cpu_broadcast_xcall(uint32_t *synch, boolean_t self_xcall, void (*func)(void *), void *parm);
static uint32_t hc_hang_after;
static volatile uint32_t hc_hanging;

static void
hc_spin_forever(__unused void *parm)
{
	(void)ml_set_interrupts_enabled(FALSE);
	for (;;) {
		__builtin_arm_yield();
	}
}

static void
hc_hang(uint32_t slot)
{
	static int parm;

	/* (into the loader's log directly as well: a hung kernel's own log never comes back to it) */
	hc_say_late("ufs: native: ufs_native_hang=%u: the kernel stops HERE, every processor spinning with interrupts "
	    "off; slot %u just rung, doorbell %08x, %u reads in flight, this kernel's list in\n", hc_hang_after, slot,
	    hc_read(UFSHC_UTRLDBR), hc_in_flight);
	cpu_broadcast_xcall(NULL, TRUE, hc_spin_forever, &parm);
}

/* Nothing more is sent from here on; whoever waits for a slot is told. */
static void
hc_off(void)
{
	hc_dead = true;
	lck_mtx_lock(&hc_lock);
	wakeup(&hc_free);
	lck_mtx_unlock(&hc_lock);
}

/*
 * Waiting for the controller. Its interrupt stays off (UEFI's setting), so completions are seen
 * by reading UTRLDBR. A waiter looks at its own bit for a short while (hc_spin_us: a small read
 * is done by then), then sleeps; one poller thread looks for all who sleep and wakes each whose
 * slot is done. So the processors are not all taken by threads spinning on the doorbell, which
 * kept others -- one woken because the volume's lock came free, say -- from running.
 */
static volatile uint32_t hc_waiting;            /* slots whose waiters sleep (hc_lock) */
static uint32_t hc_done;                        /* slots the poller has seen done, not yet collected (hc_lock) */
static bool hc_poller_asleep;
static uint32_t hc_spin_us = 40;                /* boot-arg ufs_native_spin */
static uint64_t hc_sleeps, hc_poller_polls, hc_poller_rounds;

static void
hc_poller(__unused void *arg, __unused wait_result_t wr)
{
	for (;;) {
		uint32_t waiting, db, done;

		lck_mtx_lock(&hc_lock);
		while (hc_waiting == 0) {
			hc_poller_asleep = true;
			msleep((void *)&hc_waiting, &hc_lock, PRIBIO, "ufshc-poll", NULL);
		}
		hc_poller_asleep = false;
		waiting = hc_waiting;
		lck_mtx_unlock(&hc_lock);
		hc_poller_rounds++;
		/* until one of them is done, or another waiter comes */
		while (((db = hc_read(UFSHC_UTRLDBR)) & waiting) == waiting && hc_waiting == waiting) {
			hc_poller_polls++;
			__builtin_arm_yield();
		}
		done = waiting & ~db;
		if (done != 0) {
			lck_mtx_lock(&hc_lock);
			hc_done |= done;
			hc_waiting &= ~done;
			for (uint32_t m = done; m != 0; m &= m - 1) {
				wakeup(&hc_slots[__builtin_ctz(m)]);
			}
			lck_mtx_unlock(&hc_lock);
		}
	}
}

static void hc_sleep_start(void), hc_sleep_look(void);

/* Until the controller is done with the slot's command; then whether it went well. */
static int
hc_complete(struct hc_slot *s, const char *what, bool tur)
{
	uint64_t started = mach_absolute_time(), us;
	volatile const uint8_t *r = (volatile const uint8_t *)s->ucd + UCD_RESPONSE;
	uint32_t ocs, bit = 1u << s->number;

	uint64_t polls = 1;

	while ((hc_read(UFSHC_UTRLDBR) & bit) && hc_us_since(started) < hc_spin_us) {
		polls++;
		__builtin_arm_yield();
	}
	if (hc_read(UFSHC_UTRLDBR) & bit) {
		struct timespec second = { 1, 0 };

		lck_mtx_lock(&hc_lock);
		hc_sleeps++;
		hc_waiting |= bit;
		if (hc_poller_asleep) {
			wakeup((void *)&hc_waiting);
		}
		while ((hc_done & bit) == 0) {
			(void)msleep(s, &hc_lock, PRIBIO, "ufshc-io", &second);
			us = hc_us_since(started);
			if ((hc_done & bit) == 0 && us > TIMEOUT_MS * 1000ULL) {
				hc_waiting &= ~bit;
				lck_mtx_unlock(&hc_lock);
				hc_say("ufs: native: slot %u (%s) not done in %u s (doorbell %08x, IS %08x, HCS %08x): "
				    "this path is off from now on\n", s->number, what, TIMEOUT_MS / 1000, hc_read(UFSHC_UTRLDBR),
				    hc_read(UFSHC_IS), hc_read(UFSHC_HCS));
				hc_off();
				return ETIMEDOUT;
			}
		}
		hc_done &= ~bit;
		lck_mtx_unlock(&hc_lock);
	}
	hakios_barrier();
	hc_sleep_look();
	os_atomic_add(&hc_polls, polls, relaxed);
	if (!tur) {
		os_atomic_add(&hc_wait_us, hc_us_since(started), relaxed);
	}
	ocs = s->utrd[2] & 0xff;
	if (ocs != OCS_SUCCESS || (r[0] & 0x3f) != UPIU_RESPONSE || r[3] != s->number || r[6] != 0 ||
	    (r[7] != 0 && !(tur && r[7] == 0x02))) {
		/* sense data follows the 32 bytes of the header: its length (2), then the fixed format */
		hc_say("ufs: native: slot %u (%s): OCS %x, response %02x tag %02x, response %02x status %02x, "
		    "sense key %x asc %02x ascq %02x\n", s->number, what, ocs, r[0], r[3], r[6], r[7],
		    r[34 + 2] & 0x0f, r[34 + 12], r[34 + 13]);
		if (!tur) {
			os_atomic_inc(&hc_errors, relaxed);
		}
		return EIO;
	}
	/* a good status, and the device moved fewer bytes than were asked for (or more): the rest of the buffer is the last
	 * read's, not this one's -- the response's underflow and overflow flags, and its residual count */
	if (!tur && ((r[1] & (UPIU_FLAG_UNDERFLOW | UPIU_FLAG_OVERFLOW)) != 0 || (r[12] | r[13] | r[14] | r[15]) != 0)) {
		hc_say("ufs: native: slot %u (%s): the device moved %s bytes than asked for (flags %02x, residual %u): not taken\n",
		    s->number, what, (r[1] & UPIU_FLAG_OVERFLOW) ? "more" : "fewer", r[1],
		    (uint32_t)r[12] << 24 | (uint32_t)r[13] << 16 | (uint32_t)r[14] << 8 | r[15]);
		os_atomic_inc(&hc_errors, relaxed);
		return EIO;
	}
	return 0;
}

static struct hc_slot *
hc_take(bool wait)
{
	struct hc_slot *s = NULL;
	uint64_t t0 = mach_absolute_time();

	lck_mtx_lock(&hc_lock);
	hc_lock_ticks += mach_absolute_time() - t0;
	if (hc_free == 0 && wait && !hc_dead && hc_in) {
		uint64_t w0 = mach_absolute_time();

		hc_slot_waits++;
		while (hc_free == 0 && wait && !hc_dead && hc_in) {
			msleep(&hc_free, &hc_lock, PRIBIO, "ufshc", NULL);
		}
		hc_slot_wait_ticks += mach_absolute_time() - w0;
	}
	if (hc_free != 0 && hc_in && !hc_dead) {
		uint32_t i = (uint32_t)__builtin_ctz(hc_free), f;

		hc_free &= ~(1u << i);
		s = &hc_slots[i];
		f = ++hc_in_flight;
		if (f > hc_most_in_flight) {
			hc_most_in_flight = f;
		}
		hc_flight_hist[f <= 1 ? 0 : f <= 2 ? 1 : f <= 4 ? 2 : f <= 8 ? 3 : f <= 16 ? 4 : 5]++;
	}
	lck_mtx_unlock(&hc_lock);
	return s;
}

static void
hc_give(struct hc_slot *s)
{
	uint32_t bit = 1u << (s - hc_slots);

	lck_mtx_lock(&hc_lock);
	if ((hc_retired & bit) == 0) {
		hc_free |= bit;
	}
	hc_in_flight--;
	if (hc_free == 0 && hc_in_flight == 0) {
		hc_dead = true;                 /* (every slot retired: nothing left to read with) */
	}
	wakeup(&hc_free);
	lck_mtx_unlock(&hc_lock);
}

/*
 * Bytes [offset, offset + len) of logical unit lun into dst: the blocks that cover them, a slot's
 * buffer at a time, with as many slots in flight at once as are free (at least one), the wanted
 * bytes copied out of each as it is done.
 */
int
ufshc_read(uint8_t lun, uint64_t offset, uint8_t *dst, uint64_t len)
{
	struct {
		struct hc_slot *slot;
		uint32_t lba, blocks, skip, take;
		uint8_t *to;
	} q[SLOTS];
	uint32_t head = 0, tail = 0, per = hc_slot_buffer / BLOCK;
	int error = 0;

	if (!hc_usable || !hc_in || hc_dead || hc_closed) {
		return ENXIO;
	}
	while ((len > 0 && error == 0) || head != tail) {
		/* as many more reads as there are free slots (and one, waiting for it, if none is in flight) */
		while (len > 0 && error == 0 && tail - head < SLOTS) {
			uint64_t first = offset / BLOCK, skip = offset % BLOCK;
			uint64_t blocks = (skip + len + BLOCK - 1) / BLOCK, take;
			struct hc_slot *s = hc_take(head == tail);
			struct hc_cmd c;
			int e;

			if (s == NULL) {
				if (head == tail) {
					error = ENXIO;                  /* the path went off while waiting */
				}
				break;
			}
			if (blocks > per) {
				blocks = per;
			}
			if (first + blocks > 0xffffffffULL) {
				hc_give(s);
				error = EINVAL;
				break;
			}
			take = blocks * BLOCK - skip;
			if (take > len) {
				take = len;
			}
			hc_make_read(&c, lun, (uint8_t)s->number, (uint32_t)first, (uint32_t)blocks);
			/* nothing of the buffer is left in a cache to be written back over what the controller writes */
			FlushPoC_DcacheRegion((vm_offset_t)s->data, (size_t)blocks * BLOCK);
			e = hc_place(s, &c, (uint32_t)blocks * BLOCK);
			if (e == 0) {
				e = hc_ring(s);
			}
			if (e == 0 && hc_hang_after != 0 && hc_requests >= hc_hang_after &&
			    os_atomic_cmpxchg(&hc_hanging, 0, 1, relaxed)) {
				hc_hang(s->number);
			}
			if (e != 0) {
				hc_give(s);
				error = e;
				break;
			}
			q[tail % SLOTS].slot = s;
			q[tail % SLOTS].lba = (uint32_t)first;
			q[tail % SLOTS].blocks = (uint32_t)blocks;
			q[tail % SLOTS].skip = (uint32_t)skip;
			q[tail % SLOTS].take = (uint32_t)take;
			q[tail % SLOTS].to = dst;
			tail++;
			offset += take;
			dst += take;
			len -= take;
		}
		/* the oldest one done, copied out, its slot free again */
		if (head != tail) {
			typeof(q[0]) *e = &q[head % SLOTS];
			char what[48];
			int r;

			snprintf(what, sizeof(what), "LUN %u, blocks %u..%u", lun, e->lba, e->lba + e->blocks - 1);
			r = hc_complete(e->slot, what, false);
			if (r == 0) {
				FlushPoC_DcacheRegion((vm_offset_t)e->slot->data, (size_t)e->blocks * BLOCK);
				os_atomic_inc(&hc_requests, relaxed);
				os_atomic_add(&hc_bytes, (uint64_t)e->blocks * BLOCK, relaxed);
				if (error == 0) {
					memcpy(e->to, e->slot->data + e->skip, e->take);
				}
			} else if (error == 0) {
				error = r;
			}
			if (r != ETIMEDOUT) {
				hc_give(e->slot);                       /* (a slot that never came back is not used again) */
			}
			head++;
		}
	}
	return error;
}

/* ---- (core8 stage 2) writes, inside the run's windows ---- */

static void
hc_write_said(const char *why, uint8_t lun, uint64_t lba, uint64_t blocks)
{
	if (hc_write_refused++ < 8) {
		hc_say("ufs: native: a write of %llu blocks from %llu of LUN %u: REFUSED (%s)\n", blocks, lba, lun, why);
	}
}

/*
 * Blocks [lba, lba + blocks) of unit lun from src, a slot's buffer at a time, one command in flight, each WRITE(10) with
 * force unit access. Only while writes are on and every block is inside one window -- looked at here before anything is
 * sent (so a write the windows do not take is not half done), and for every command again as it goes into its slot.
 * 0, or the first error (the rest is not sent: what went before it is on the medium, what the caller reads back says so).
 */
int
ufshc_write(uint8_t lun, uint64_t lba, const uint8_t *src, uint64_t blocks)
{
	uint64_t per = hc_slot_buffer / BLOCK;
	int error = 0;

	if (!hc_usable || !hc_in || hc_dead || hc_closed) {
		return ENXIO;
	}
	if (!hc_writes_on) {
		hc_write_said("writes are off", lun, lba, blocks);
		return EPERM;
	}
	if (src == NULL || blocks == 0 || !hc_window_has(hc_win, hc_win_n, lun, lba, blocks)) {
		hc_write_said("not inside one window", lun, lba, blocks);
		return EPERM;
	}
	while (blocks > 0 && error == 0) {
		uint64_t k = blocks > per ? per : blocks;
		struct hc_slot *s = hc_take(true);
		struct hc_cmd c;
		char what[56];

		if (s == NULL) {
			error = ENXIO;                  /* the path went off while waiting */
			break;
		}
		memcpy(s->data, src, (size_t)(k * BLOCK));
		/* the bytes out of this core's cache, into memory, where the controller takes them from */
		FlushPoC_DcacheRegion((vm_offset_t)s->data, (size_t)(k * BLOCK));
		hc_make_write(&c, lun, (uint8_t)s->number, (uint32_t)lba, (uint32_t)k);
		error = hc_place(s, &c, (uint32_t)(k * BLOCK));
		if (error == 0) {
			error = hc_ring(s);
		}
		if (error == 0) {
			snprintf(what, sizeof(what), "WRITE LUN %u, blocks %llu..%llu", lun, lba, lba + k - 1);
			error = hc_complete(s, what, false);
		}
		if (error != ETIMEDOUT) {
			hc_give(s);                     /* (a slot that never came back is not used again) */
		}
		if (error == 0) {
			os_atomic_inc(&hc_writes, relaxed);
			os_atomic_add(&hc_write_bytes, k * BLOCK, relaxed);
			lba += k;
			src += k * BLOCK;
			blocks -= k;
		}
	}
	if (error != 0) {
		os_atomic_inc(&hc_write_errors, relaxed);
	}
	return error;
}

/* SYNCHRONIZE CACHE(10) of unit lun, which must have a window: whatever was written there before is on the medium */
int
ufshc_sync(uint8_t lun)
{
	struct hc_slot *s;
	struct hc_cmd c;
	int error;

	if (!hc_usable || !hc_in || hc_dead || hc_closed) {
		return ENXIO;
	}
	if (!hc_writes_on || !hc_window_on_unit(hc_win, hc_win_n, lun)) {
		hc_write_said("a cache flush of a unit without a window, or writes off", lun, 0, 0);
		return EPERM;
	}
	s = hc_take(true);
	if (s == NULL) {
		return ENXIO;
	}
	hc_make_sync(&c, lun, (uint8_t)s->number);
	error = hc_place(s, &c, 0);
	if (error == 0) {
		error = hc_ring(s);
	}
	if (error == 0) {
		error = hc_complete(s, "SYNCHRONIZE CACHE", false);
	}
	if (error != ETIMEDOUT) {
		hc_give(s);
	}
	if (error == 0) {
		os_atomic_inc(&hc_syncs, relaxed);
	} else {
		os_atomic_inc(&hc_write_errors, relaxed);
	}
	return error;
}

/* (core8) the list kept in for the rest of the run: ufshc_switch_out refuses from now on (the end of the run still puts
 * UEFI's back, hakios_ufs_quiesce) */
void
ufshc_own(bool on)
{
	lck_mtx_lock(&hc_lock);
	hc_own = on;
	lck_mtx_unlock(&hc_lock);
	if (on) {
		hc_sleep_start();
	} else if (hc_sleeps_idle) {
		hc_sleeps_idle = false;
		hc_write(UFSHC_AHIT, 0);
	}
	hc_say("ufs: native: this kernel's list %s\n", on ? "stays in for the rest of the run (own): nothing more of the loader's "
	    "mailbox until the run ends" : "may go out again");
}

/* ---- the link asleep while nothing is asked ---- */

/*
 * UFSHCI's auto-hibernate (2026-12-18): with a time in AHIT the controller takes the link to HIBERN8 by itself once it
 * has been idle that long, and back at the next doorbell. Boot-arg ufs_ah8=US (0, the default: never, as UEFI leaves it;
 * 5000 is what HyperOS uses on popsicle). Only with the list this kernel's for the run (ufshc_own): the loader's own
 * driver is never left with a link it did not put to sleep. The encoding is Linux's (ufshcd_us_to_ahit).
 */
static void
hc_sleep_start(void)
{
	uint32_t us = 0, n, scale = 0, cap = hc_read(UFSHC_CAP);

	if (!PE_parse_boot_argn("ufs_ah8", &us, sizeof(us)) || us == 0) {
		return;
	}
	if ((cap & CAP_AH8) == 0) {
		hc_say("ufs: native: ufs_ah8=%u: the controller has no auto-hibernate (CAP %08x)\n", us, cap);
		return;
	}
	for (n = MIN(us, 1000000); n > AHIT_TIMER; n /= 10) {
		scale++;
	}
	hc_sleep_is = hc_read(UFSHC_IS) & IS_HIBERNATE;
	hc_sleep_reg = scale << AHIT_SCALE_SHIFT | n;
	hc_write(UFSHC_AHIT, hc_sleep_reg);
	if (hc_read(UFSHC_AHIT) != hc_sleep_reg) {
		hc_say("ufs: native: ufs_ah8=%u: AHIT %08x asked, %08x read back: left off\n", us, hc_sleep_reg, hc_read(UFSHC_AHIT));
		hc_write(UFSHC_AHIT, 0);
		return;
	}
	hakios_barrier();
	hc_sleeps_idle = true;
	hc_say("ufs: native: the link sleeps after %u us idle (AHIT %08x; IS %08x)\n", us, hc_sleep_reg, hc_read(UFSHC_IS));
}

/* after a command: a hibernate that failed (IS.UHES/UHXS) turns it off for the rest of the run */
static void
hc_sleep_look(void)
{
	uint32_t is;

	if (!hc_sleeps_idle || ((is = hc_read(UFSHC_IS)) & IS_HIBERNATE & ~hc_sleep_is) == 0) {
		return;
	}
	if (os_atomic_inc(&hc_sleep_errors, relaxed) == 1) {
		hc_write(UFSHC_AHIT, 0);
		hc_sleeps_idle = false;
		hc_say("ufs: native: the link's hibernate went wrong (IS %08x, HCS %08x): no more of it\n", is, hc_read(UFSHC_HCS));
	}
}

/*
 * Awake for good, for whoever has the controller next: slot 0's TEST UNIT READY (hc_prove left it there) wakes the link,
 * and the timer is stopped in the time it then stays awake. At the run's end: no locks, the other processors stopped.
 */
static void
hc_sleep_end(void)
{
	uint64_t t;

	if (!hc_sleeps_idle) {
		return;
	}
	hc_sleeps_idle = false;
	if (hc_in && hc_read(UFSHC_UTRLDBR) == 0 && hc_read(UFSHC_UTRLBA) == hc_list_lo && hc_read(UFSHC_UTRLBAU) == hc_list_hi) {
		hc_write(UFSHC_UTRLDBR, 1u << SLOT_PROOF);
		for (t = mach_absolute_time(); (hc_read(UFSHC_UTRLDBR) & (1u << SLOT_PROOF)) && hc_us_since(t) < 1000000;) {
			__builtin_arm_yield();
		}
	}
	hc_write(UFSHC_AHIT, 0);
	hc_say_late("ufs: native: at the end: the link awake for good (AHIT %08x, IS %08x, doorbell %08x)\n", hc_read(UFSHC_AHIT),
	    hc_read(UFSHC_IS), hc_read(UFSHC_UTRLDBR));
}

/* ---- the proof, and the switches ---- */

/*
 * UEFI's slot 0 holds a read (what the controller would run were it to take no notice of this list).
 * (core8, 2026-12-18) Looked at past the caches: the host is coherent on popsicle (dma-coherent), so UEFI may keep its list
 * and descriptors in cached memory, where this kernel's uncached mapping would see an older command than the controller
 * does. The lines of both are cleaned out of every core's cache first (DC CIVAC, by an uncached address: to all of them).
 */
static const char *
hc_uefi_slot0(uint8_t *upiu, uint32_t *dw0)
{
	uint64_t ucd;
	volatile const uint8_t *u;

	if (hc_clean) {
		FlushPoC_DcacheRegion((vm_offset_t)hc_uefi_list, 32);
	}
	ucd = (uint64_t)hc_uefi_list[5] << 32 | hc_uefi_list[4];
	*dw0 = hc_uefi_list[0];
	if (ucd < hc_uefi_map_pa || ucd + 32 > hc_uefi_map_pa + hc_uefi_map_size) {
		return "UEFI's command descriptor is not where it was";
	}
	u = (volatile const uint8_t *)(hc_uefi_map_va + (ucd - hc_uefi_map_pa));
	if (hc_clean) {
		FlushPoC_DcacheRegion((vm_offset_t)u, 32);
	}
	for (int i = 0; i < 32; i++) {
		upiu[i] = u[i];
	}
	return hc_refusal(upiu, *dw0, 0xff, true) == NULL ? NULL : "UEFI's slot 0 does not hold a read";
}

/*
 * (core8, menu100) The probe's look at UEFI's slot 0. The loader's last command before the jump is the flush of its log
 * (run.c flush_log, slot.c menu_keep_log), and the probe runs before this kernel has asked the loader for anything: slot 0
 * then holds that flush. So the loader is asked for one plain read (nudge, board/ufs.c) and slot 0 looked at again, up to
 * 33 times (once round 32 slots, were UEFI's driver to take them in turn). What is accepted stays the same: a read.
 * A read the loader does not answer ends it: nobody is there, and each would wait its whole time.
 */
#define HC_NUDGES       33
static const char *
hc_uefi_slot0_nudged(int (*nudge)(void), uint8_t *upiu, uint32_t *dw0)
{
	const char *no = hc_uefi_slot0(upiu, dw0);
	uint8_t was = upiu[16];
	unsigned k = 0;
	int e = 0;

	while (no != NULL && nudge != NULL && k < HC_NUDGES && e == 0) {
		k++;
		e = nudge();
		no = hc_uefi_slot0(upiu, dw0);
	}
	if (k != 0) {
		hc_say("ufs: native: UEFI's slot 0 held CDB %02x; after %u reads asked of the loader (%d) CDB %02x, LUN %02x, tag %02x: "
		    "%s\n", was, k, e, upiu[16], upiu[2], upiu[3], no == NULL ? "a read" : "still not a read");
	}
	return no;
}

/* This kernel's slot 0: TEST UNIT READY rung, and its status must come back in this list */
static int
hc_prove(void)
{
	struct hc_slot *s = &hc_slots[SLOT_PROOF];
	struct hc_cmd c;
	uint32_t ocs;
	int e;

	hc_make_tur(&c, (uint8_t)__builtin_ctz(hc_lun_mask), SLOT_PROOF);
	e = hc_place(s, &c, 0);
	if (e == 0) {
		e = hc_ring(s);
	}
	if (e == 0) {
		e = hc_complete(s, "the proof's TEST UNIT READY", true);
	}
	ocs = s->utrd[2] & 0xff;
	hc_proofs++;
	if (e != 0 || ocs != OCS_SUCCESS) {
		hc_say("ufs: native: proof FAILED (%d): this list's slot 0 has OCS %x after its doorbell -- the controller "
		    "did not run it from this list\n", e, ocs);
		return e != 0 ? e : EIO;
	}
	lck_mtx_lock(&hc_lock);
	hc_proven = true;
	lck_mtx_unlock(&hc_lock);
	hc_say("ufs: native: proof: TEST UNIT READY in this list's slot 0 came back here (OCS 0, response %02x, status %02x)\n",
	    ((volatile const uint8_t *)s->ucd)[UCD_RESPONSE + 6], ((volatile const uint8_t *)s->ucd)[UCD_RESPONSE + 7]);
	return 0;
}

struct hc_put_back_result {
	uint32_t db_before, db_after_clear, lo, hi, rsr, db, is, cnr, cnr_ours;
	bool cleared, ok;
};

/*
 * UEFI's list back into the controller: what is in flight waited for (1 s), cleared if it does
 * not finish (every slot of this list is this kernel's), the list stopped, UEFI's address
 * written, the list started, read back. Interrupts off, no locks, no printing (the quiesce).
 */
static void
hc_put_back(struct hc_put_back_result *r)
{
	uint64_t t;

	bzero(r, sizeof(*r));
	for (t = mach_absolute_time(); (r->db_before = hc_read(UFSHC_UTRLDBR)) != 0 && hc_us_since(t) < 1000000;) {
		__builtin_arm_yield();
	}
	if (r->db_before != 0 && hc_read(UFSHC_UTRLBA) == hc_list_lo && hc_read(UFSHC_UTRLBAU) == hc_list_hi) {
		r->cleared = true;
		hc_retired |= r->db_before;     /* (the device is not told: it may yet finish them) */
		hc_free &= ~r->db_before;
		hc_write(UFSHC_UTRLCLR, 0);
		for (t = mach_absolute_time(); (r->db_after_clear = hc_read(UFSHC_UTRLDBR)) != 0 && hc_us_since(t) < 1000000;) {
			__builtin_arm_yield();
		}
	}
	/* the completion notifications this kernel's requests left: exactly those bits, written with ones */
	r->cnr_ours = hc_read(UFSHC_UTRLCNR) & ~hc_cnr_in;
	if (r->cnr_ours != 0) {
		hc_write(UFSHC_UTRLCNR, r->cnr_ours);
	}
	hc_write(UFSHC_UTRLRSR, 0);
	for (t = mach_absolute_time(); (hc_read(UFSHC_UTRLRSR) & 1) && hc_us_since(t) < 5000;) {
		__builtin_arm_yield();
	}
	hc_write(UFSHC_UTRLBA, hc_loader.uefi_lo);
	hc_write(UFSHC_UTRLBAU, hc_loader.uefi_hi);
	hc_write(UFSHC_UTRLRSR, 1);
	r->lo = hc_read(UFSHC_UTRLBA);
	r->hi = hc_read(UFSHC_UTRLBAU);
	r->rsr = hc_read(UFSHC_UTRLRSR);
	r->db = hc_read(UFSHC_UTRLDBR);
	r->is = hc_read(UFSHC_IS);
	r->cnr = hc_read(UFSHC_UTRLCNR);
	r->ok = r->lo == hc_loader.uefi_lo && r->hi == hc_loader.uefi_hi && (r->rsr & 1);
	if (r->ok) {
		*hc_loader.list_in = 0;
		(*hc_loader.switched_out)++;
		hc_switch_out_count++;
	}
}

static void
hc_put_back_print(const char *why, const struct hc_put_back_result *r, bool late)
{
	void (*say)(const char *, ...) = late ? hc_say_late : hc_say;

	if (r->cleared) {
		say("ufs: native: %s: doorbell %08x did not clear in 1 s: this kernel's slots cleared (UTRLCLR), doorbell "
		    "then %08x\n", why, r->db_before, r->db_after_clear);
	}
	say("ufs: native: %s: transfer list %s UEFI's %08x:%08x (run %u, doorbell %08x; IS %08x, at the switch %08x; "
	    "completion %08x after clearing this kernel's %08x, at the switch %08x%s)\n", why, r->ok ? "back to" :
	    "NOT BACK TO", r->hi, r->lo, r->rsr, r->db, r->is, hc_is_in, r->cnr, r->cnr_ours, hc_cnr_in,
	    r->cnr == hc_cnr_in ? ", as it was" : ", NOT AS IT WAS");
}

/*
 * This kernel's list into the controller (the caller holds the loader's mailbox: nothing is asked
 * of UEFI meanwhile). prove: then slot 0's TEST UNIT READY, before anything is read.
 */
int
ufshc_switch_in(bool prove)
{
	uint32_t lo, hi, db, rsr, hcs, uefi_dw0 = 0;
	uint8_t uefi_upiu[32] = { 0 };
	const char *no = NULL;
	struct hc_put_back_result undo;
	boolean_t istate;
	bool undone = false;

	if (!hc_usable || hc_dead || hc_closed) {
		return ENXIO;
	}
	lck_mtx_lock(&hc_lock);
	if (hc_in) {
		lck_mtx_unlock(&hc_lock);
		return 0;
	}
	istate = ml_set_interrupts_enabled(FALSE);
	if (*hc_loader.take_back != 0) {
		no = "the loader has taken the controller back";
	} else if (hc_retired & (1u << SLOT_PROOF)) {
		no = "the proof's slot was cleared once, and its command may yet come back";
	} else {
		no = hc_uefi_slot0(uefi_upiu, &uefi_dw0);
	}
	lo = hc_read(UFSHC_UTRLBA);
	hi = hc_read(UFSHC_UTRLBAU);
	db = hc_read(UFSHC_UTRLDBR);
	rsr = hc_read(UFSHC_UTRLRSR);
	hcs = hc_read(UFSHC_HCS);
	if (no == NULL) {
		if (lo != hc_loader.uefi_lo || hi != hc_loader.uefi_hi) {
			no = "the controller's list is not UEFI's";
		} else if (db != 0) {
			no = "a request in flight";
		} else if ((rsr & 1) == 0 || (hcs & HCS_UTRLRDY) == 0) {
			no = "the list is not running, or not ready";
		}
	}
	if (no == NULL) {
		uint64_t t;

		hc_is_in = hc_read(UFSHC_IS);
		hc_cnr_in = hc_read(UFSHC_UTRLCNR);
		hc_write(UFSHC_UTRLRSR, 0);
		for (t = mach_absolute_time(); (hc_read(UFSHC_UTRLRSR) & 1) && hc_us_since(t) < 5000;) {
			__builtin_arm_yield();
		}
		if (hc_read(UFSHC_UTRLRSR) & 1) {
			no = "the list did not stop";
			hc_write(UFSHC_UTRLRSR, 1);     /* (UEFI's list, running, as it was) */
		} else {
			hc_write(UFSHC_UTRLBA, hc_list_lo);
			hc_write(UFSHC_UTRLBAU, hc_list_hi);
			hc_write(UFSHC_UTRLRSR, 1);
			lo = hc_read(UFSHC_UTRLBA);
			hi = hc_read(UFSHC_UTRLBAU);
			rsr = hc_read(UFSHC_UTRLRSR);
			if (lo != hc_list_lo || hi != hc_list_hi || (rsr & 1) == 0) {
				no = "the controller did not take this list";
				hc_put_back(&undo);
				undone = true;
				hc_lost = !undo.ok;
			} else {
				hc_in = true;
				hc_proven = !prove;     /* (no read is rung before the proof has come back) */
				*hc_loader.cnr_at_switch = hc_cnr_in;
				*hc_loader.list_in = 1;
				(*hc_loader.switched_in)++;
				hc_switch_in_count++;
			}
		}
	}
	ml_set_interrupts_enabled(istate);
	lck_mtx_unlock(&hc_lock);
	if (undone) {
		hc_put_back_print("undoing", &undo, false);
		if (!undo.ok) {
			hc_say("ufs: native: this kernel's list may still be in the controller: nothing more is asked of UEFI's driver, "
			    "nor of this one, until the phone restarts\n");
			hc_off();
		}
	}
	if (no != NULL) {
		hc_say("ufs: native: this kernel's list not put in: %s (list %08x:%08x, doorbell %08x, run %08x, HCS %08x; UEFI's "
		    "slot 0 %08x, CDB %02x)\n", no, hi, lo, db, rsr, hcs, uefi_dw0, uefi_upiu[16]);
		return EIO;
	}
	hc_say("ufs: native: transfer list switched from UEFI's %08x:%08x to this kernel's %08x:%08x (doorbell 0, run %u; "
	    "IS %08x, completion %08x; UEFI's slot 0 holds a read: %08x, CDB %02x)\n", hc_loader.uefi_hi,
	    hc_loader.uefi_lo, hi, lo, rsr, hc_is_in, hc_cnr_in, uefi_dw0, uefi_upiu[16]);
	if (prove) {
		int e = hc_prove();

		if (e != 0) {
			ufshc_switch_out("after the failed proof");
			hc_off();
			return e;
		}
	}
	return 0;
}

/* UEFI's list back (the caller holds the loader's mailbox) */
int
ufshc_switch_out(const char *why)
{
	struct hc_put_back_result r;
	uint64_t started;
	boolean_t istate;

	lck_mtx_lock(&hc_lock);
	if (!hc_in) {
		lck_mtx_unlock(&hc_lock);
		return 0;
	}
	if (hc_own) {
		/* (core8) no way back during the run: nobody may be on core 0 to take the controller (cpus=8) */
		lck_mtx_unlock(&hc_lock);
		hc_say("ufs: native: the list is this kernel's for the run (own): not put out (%s)\n", why);
		return EPERM;
	}
	hc_in = false;                          /* nothing more is rung */
	wakeup(&hc_free);
	lck_mtx_unlock(&hc_lock);
	/* what is in flight finishes (whoever waits for it sees it done) */
	for (started = mach_absolute_time(); hc_read(UFSHC_UTRLDBR) != 0 && hc_us_since(started) < 2000000;) {
		IOSleep(1);
	}
	lck_mtx_lock(&hc_lock);
	istate = ml_set_interrupts_enabled(FALSE);
	hc_put_back(&r);
	ml_set_interrupts_enabled(istate);
	lck_mtx_unlock(&hc_lock);
	hc_put_back_print(why, &r, false);
	if (!r.ok) {
		hc_lost = true;
		hc_say("ufs: native: this kernel's list may still be in the controller: nothing more is asked of UEFI's driver, "
		    "nor of this one, until the phone restarts\n");
		hc_off();
		return EIO;
	}
	return 0;
}

/* this kernel's list is in the controller -- or may be: one not seen to go back counts as in (UEFI's driver must not ring) */
bool
ufshc_list_in(void)
{
	return hc_in || hc_lost;
}

bool
ufshc_available(void)
{
	return hc_usable && !hc_dead && !hc_closed;
}

void
ufshc_set_luns(uint32_t mask)
{
	hc_lun_mask = mask & 0xff;
}

static void
hc_report(const char *when, bool late)
{
	(late ? hc_say_late : hc_say)("ufs: native: %s: %llu reads, %llu errors, %llu bytes, %llu ms waiting (summed over reads), at most %llu "
	    "in flight, %llu refused, list in %llu times and out %llu times, %llu proofs%s\n", when, hc_requests, hc_errors,
	    hc_bytes, hc_wait_us / 1000, hc_most_in_flight, hc_refused, hc_switch_in_count, hc_switch_out_count, hc_proofs,
	    hc_dead ? "; THE PATH IS OFF" : "");
	{
		uint64_t wait_ns, lock_ns;

		absolutetime_to_nanoseconds(hc_slot_wait_ticks, &wait_ns);
		absolutetime_to_nanoseconds(hc_lock_ticks, &lock_ns);
		(late ? hc_say_late : hc_say)("ufs: native: %s: %llu doorbell reads while waiting (%llu a read), %llu waits for a "
		    "free slot (%llu ms), %llu ms taking the slots' lock; reads put in with 1 in flight %llu, 2 %llu, 3-4 %llu, "
		    "5-8 %llu, 9-16 %llu, more %llu\n", when, hc_polls, hc_requests ? hc_polls / hc_requests : 0, hc_slot_waits,
		    wait_ns / 1000000, lock_ns / 1000000, hc_flight_hist[0], hc_flight_hist[1], hc_flight_hist[2],
		    hc_flight_hist[3], hc_flight_hist[4], hc_flight_hist[5]);
		(late ? hc_say_late : hc_say)("ufs: native: %s: waiters spin %u us, then sleep: %llu slept; the poller %llu "
		    "rounds, %llu doorbell reads\n", when, hc_spin_us, hc_sleeps, hc_poller_rounds, hc_poller_polls);
	}
	if (hc_sleep_reg != 0) {
		/* (how often the hardware itself went to sleep and came back: Qualcomm's own counters, only read) */
		(late ? hc_say_late : hc_say)("ufs: native: %s: the link's own sleep %s (AHIT %08x), slept %u times, woke %u, %llu "
		    "errors\n", when, hc_sleeps_idle ? "on" : "off", hc_sleep_reg, hc_read(UFSHC_QCOM_H8_IN),
		    hc_read(UFSHC_QCOM_H8_OUT), hc_sleep_errors);
	}
	if (hc_win_sealed || hc_write_refused != 0) {
		(late ? hc_say_late : hc_say)("ufs: native: %s: writes %s: %llu WRITE(10) (%llu bytes), %llu cache flushes, %llu errors, "
		    "%llu refused; %u windows%s\n", when, hc_writes_on ? "on" : "off", hc_writes, hc_write_bytes, hc_syncs,
		    hc_write_errors, hc_write_refused, hc_win_n, hc_own ? "; the list this kernel's for the run" : "");
	}
}

void
ufshc_report(const char *when)
{
	if (hc_usable) {
		hc_report(when, false);
	}
}

/* ---- (core8) the SMMU's mapping of the controller's stream, read only ---- */

/*
 * The SoC's SMMU (MMU-500, SMMUv2; bsd/dev/board/smmu.h): which stream-match group takes the controller's stream (ufs_sid,
 * default 0x60), what its stream-to-context register does with it, and -- if a context bank translates it -- whether that
 * bank's tables map every page of this kernel's slot buffers and of the loader's area to itself. Nothing is written.
 */
static vm_offset_t hc_smmu_va;
static struct { uint64_t pa; vm_offset_t va; } hc_tmap[16];
static uint32_t hc_tmap_n;
static uint64_t hc_tread;                       /* table reads made (a bound on the walk) */

static uint32_t
hc_smmu_rd(vm_offset_t base, uint32_t off)
{
	return *(volatile uint32_t *)(base + off);
}

/* a 64-bit word of physical memory the SMMU's tables are in, through a mapping of its page made once, uncached, read only */
static bool
hc_phys64(uint64_t pa, uint64_t *v)
{
	uint64_t page = pa & ~(uint64_t)PAGE_MASK;
	vm_offset_t va = 0;

	if ((pa & 7) != 0 || ++hc_tread > 200000) {
		return false;
	}
	for (uint32_t i = 0; i < hc_tmap_n && i < 16; i++) {
		if (hc_tmap[i].pa == page) {
			va = hc_tmap[i].va;
			break;
		}
	}
	if (va == 0) {
		va = ml_io_map_unmappable((vm_offset_t)page, PAGE_SIZE, VM_WIMG_WCOMB);
		if (va == 0) {
			return false;
		}
		hc_tmap[hc_tmap_n % 16].pa = page;
		hc_tmap[hc_tmap_n % 16].va = va;
		hc_tmap_n++;
	}
	*v = *(volatile uint64_t *)(va + (vm_offset_t)(pa - page));
	return true;
}

/* An address of the stream through tables at ttbr (4 KB granule, ia bits of input, starting at level), as the SMMU walks */
static bool
hc_smmu_walk(uint64_t ttbr, unsigned ia, int level, uint64_t va, uint64_t *pa)
{
	uint64_t table = ttbr & 0x0000fffffffff000ULL;

	if (ia < 25 || ia > 48 || level < 0 || level > 3 || (va >> ia) != 0) {
		return false;
	}
	for (bool first = true; level <= 3; level++, first = false) {
		unsigned shift = 12 + 9 * (unsigned)(3 - level);
		uint64_t index = va >> shift, d;

		/* the start level may have more than 512 entries (stage 2's tables side by side), no other */
		index &= first ? ((ia - shift >= 64 ? ~0ULL : (1ULL << (ia - shift)) - 1)) : 511;
		if (!hc_phys64(table + index * 8, &d) || (d & 1) == 0) {
			return false;
		}
		if (level < 3 && (d & 3) == 1) {
			uint64_t m = (1ULL << shift) - 1;

			if (level == 0) {
				return false;
			}
			*pa = (d & 0x0000fffffffff000ULL & ~m) | (va & m);
			return true;
		}
		if ((d & 3) != 3) {
			return false;
		}
		if (level == 3) {
			*pa = (d & 0x0000fffffffff000ULL) | (va & 0xfff);
			return true;
		}
		table = d & 0x0000fffffffff000ULL;
	}
	return false;
}

/* 0 the stream reaches ranges [pa, pa + len) at those very addresses; else why not (said) */
struct hc_range {
	uint64_t pa, len;
};

static const char *
hc_smmu_check(const struct hc_range *r, uint32_t nr)
{
	uint32_t scr0, idr0, idr1, groups, pages, psize, s2cr = 0, smr = 0, matched = 0, bank, cbar, cba2r, sctlr, tcr;
	uint64_t ttbr, checked = 0;
	vm_offset_t cb;
	unsigned ia;
	int level;

	if (hc_smmu_skip) {
		hc_say("ufs: native: SMMU not looked at (ufs_smmu=0)\n");
		return NULL;
	}
	/* (the global space: page 0 and page 1 -- GR1, the context banks' attributes -- whatever the page size, 4 or 64 KB) */
	hc_smmu_va = ml_io_map((vm_offset_t)hc_smmu_pa, 0x20000);
	scr0 = hc_smmu_rd(hc_smmu_va, 0x000);
	idr0 = hc_smmu_rd(hc_smmu_va, 0x020);
	idr1 = hc_smmu_rd(hc_smmu_va, 0x024);
	groups = idr0 & 0xff;
	pages = 1u << (((idr1 >> 28) & 7) + 1);
	psize = (idr1 & (1u << 31)) ? 0x10000 : 0x1000;
	if (scr0 & 1) {
		hc_say("ufs: native: SMMU at %llx: off as a whole (SCR0 %08x): the stream is not translated\n", hc_smmu_pa, scr0);
		return NULL;
	}
	for (uint32_t i = 0; i < groups && i < 128; i++) {
		uint32_t m = hc_smmu_rd(hc_smmu_va, 0x800 + 4 * i), s;

		if ((m & (1u << 31)) == 0 || ((hc_sid ^ (m & 0x7fff)) & ~((m >> 16) & 0x7fff) & 0x7fff) != 0) {
			continue;
		}
		s = hc_smmu_rd(hc_smmu_va, 0xc00 + 4 * i);
		if (matched++ != 0 && s != s2cr) {
			hc_say("ufs: native: SMMU: stream %#x matched by two groups that differ (S2CR %08x, %08x)\n", hc_sid, s2cr, s);
			return "two SMMU stream groups take the controller's stream differently";
		}
		s2cr = s;
		smr = m;
	}
	if (matched == 0) {
		bool faults = (scr0 & (1u << 10)) != 0;

		hc_say("ufs: native: SMMU at %llx: no group takes stream %#x (%u groups, SCR0 %08x): unmatched streams %s\n",
		    hc_smmu_pa, hc_sid, groups, scr0, faults ? "FAULT" : "bypass");
		return faults ? "the controller's stream is not one the SMMU knows (ufs_sid?), and such streams fault" : NULL;
	}
	hc_say("ufs: native: SMMU at %llx: stream %#x by SMR %08x, S2CR %08x\n", hc_smmu_pa, hc_sid, smr, s2cr);
	switch ((s2cr >> 16) & 3) {
	case 1:
		hc_say("ufs: native: SMMU: the stream bypasses translation: this kernel's buffers are reached as they are\n");
		return NULL;
	case 0:
		break;
	default:
		return "the SMMU faults the controller's stream";
	}
	bank = s2cr & 0xff;
	cbar = hc_smmu_rd(hc_smmu_va, psize + 4 * bank);
	cba2r = hc_smmu_rd(hc_smmu_va, psize + 0x800 + 4 * bank);
	cb = ml_io_map((vm_offset_t)(hc_smmu_pa + (uint64_t)(pages + bank) * psize), 0x1000);
	sctlr = hc_smmu_rd(cb, 0x00);
	tcr = hc_smmu_rd(cb, 0x30);
	ttbr = (uint64_t)hc_smmu_rd(cb, 0x24) << 32 | hc_smmu_rd(cb, 0x20);
	hc_say("ufs: native: SMMU: context bank %u: CBAR %08x, CBA2R %08x, SCTLR %08x, TCR %08x, TTBR0 %016llx\n", bank, cbar, cba2r,
	    sctlr, tcr, ttbr);
	if ((sctlr & 1) == 0) {
		hc_say("ufs: native: SMMU: its translation is off: this kernel's buffers are reached as they are\n");
		return NULL;
	}
	if ((cba2r & 1) == 0 || ((tcr >> 14) & 3) != 0) {
		return "the stream's SMMU context is not one this check reads (AArch64, 4 KB pages)";
	}
	ia = 64 - (tcr & 0x3f);
	switch ((cbar >> 16) & 3) {
	case 0:                                 /* stage 2: SL0 says where the walk starts */
		level = 2 - (int)((tcr >> 6) & 3);
		break;
	case 1:                                 /* stage 1, stage 2 bypassed */
		level = 3 - (int)((ia - 13) / 9);
		break;
	default:
		return "the stream's SMMU context is nested or faults its second stage";
	}
	for (uint32_t i = 0; i < nr; i++) {
		for (uint64_t at = r[i].pa & ~0xfffULL; at < r[i].pa + r[i].len; at += 0x1000) {
			uint64_t out = 0;

			if (!hc_smmu_walk(ttbr, ia, level, at, &out) || out != at) {
				hc_say("ufs: native: SMMU: %llx is %s by the stream's tables: NOT one to one\n", at,
				    hc_smmu_walk(ttbr, ia, level, at, &out) ? "mapped elsewhere" : "not mapped");
				return "the SMMU does not map this kernel's buffers one to one for the controller (on SM8550 that reset "
				       "the phone): native not used";
			}
			checked++;
		}
	}
	hc_say("ufs: native: SMMU: the stream's tables map all %llu pages of this kernel's buffers and the loader's area one to one "
	    "(%llu table reads)\n", checked, hc_tread);
	return NULL;
}

/* ---- the probe ---- */

/*
 * What the controller looks like as UEFI left it, and whether this kernel may put a list of its
 * own in (only == true: say so and do not use it).
 */
bool
ufshc_probe(const struct ufshc_loader *loader, bool only)
{
	uint32_t cap, ver, hcs, hce, is, ie, iacr, ahit, base, baseu, db, rsr, cnr, tm_base, tm_baseu, tm_db, tm_rsr;
	uint32_t uefi_dw0 = 0, slots = 31, hci4 = 0, mem_cfg = 0;
	uint8_t uefi_upiu[32] = { 0 };
	uint64_t uefi_pa;
	const char *no = NULL;
	vm_offset_t area;

	if (!hc_whitelist_selftest()) {
		return false;
	}
	hc_loader = *loader;
	/* (core8) ufs_hci4=1: a UFSHCI 4.x host too, if UEFI drives it through the legacy list (board/ufs.c says the rest) */
	if (!PE_parse_boot_argn("ufs_hci4", &hci4, sizeof(hci4))) {
		uint32_t c8 = 0;

		/* (core8 stage 2) c8=BITS, any of its bits, is ufs_hci4=1 too (board/ufs.c) */
		if (PE_parse_boot_argn("c8", &c8, sizeof(c8)) && (c8 & 63) != 0) {
			hci4 = 1;
		}
	}
	/*
	 * ufs_native_buffer=BYTES: each slot's buffer, whole blocks up to 4 MB (default 256 KB).
	 * ufs_native_slots=N: how many slots carry reads, 1 to 31 (default 31).
	 */
	PE_parse_boot_argn("ufs_native_buffer", &hc_slot_buffer, sizeof(hc_slot_buffer));
	if (hc_slot_buffer < BLOCK || hc_slot_buffer > (4u << 20) || hc_slot_buffer % BLOCK) {
		hc_slot_buffer = SLOT_BUFFER_DEFAULT;
	}
	PE_parse_boot_argn("ufs_native_slots", &slots, sizeof(slots));
	if (slots < 1 || slots > SLOTS - 1) {
		slots = SLOTS - 1;
	}
	PE_parse_boot_argn("ufs_native_leave", &hc_leave, sizeof(hc_leave));
	PE_parse_boot_argn("ufs_native_hang", &hc_hang_after, sizeof(hc_hang_after));
	/* (core8) the SMMU look (ufs_hci4=1): ufs_smmu=0 skips it, ufs_sid= / ufs_smmu_pa= say where to look */
	{
		uint32_t look = 1;

		PE_parse_boot_argn("ufs_smmu", &look, sizeof(look));
		hc_smmu_skip = look == 0;
	}
	PE_parse_boot_argn("ufs_sid", &hc_sid, sizeof(hc_sid));
	PE_parse_boot_argn("ufs_smmu_pa", &hc_smmu_pa, sizeof(hc_smmu_pa));
	hc_at = loader->hc_pa;
	if (loader->hc_pa == 0 || (loader->hc_pa & 0xfff) || loader->area_pa == 0 || loader->slots != SLOTS || (loader->area_pa & 0x3ff) ||
	    loader->ucd_size < UCD_PRDT + 16 * (hc_slot_buffer / PRD_MAX + 1) || (loader->ucd_offset & 0x7f) ||
	    (loader->ucd_size & 0x7f) || loader->ucd_offset < SLOTS * 32 ||
	    loader->area_size < loader->ucd_offset + SLOTS * loader->ucd_size) {
		hc_say("ufs: native: not used: the loader offers no area for a list (or not one as expected: controller %llx, "
		    "area %llx of %u, command descriptors at %u of %u)\n", loader->hc_pa, loader->area_pa, loader->area_size,
		    loader->ucd_offset, loader->ucd_size);
		return false;
	}
	if (pmap_valid_address(loader->area_pa) || pmap_valid_address(loader->area_pa + loader->area_size - 1)) {
		hc_say("ufs: native: not used: the loader's area %llx is memory this kernel manages\n", loader->area_pa);
		return false;
	}
	hc = ml_io_map(UFSHC_PHYS, UFSHC_SIZE);
	cap = hc_read(UFSHC_CAP);
	ver = hc_read(UFSHC_VER);
	hcs = hc_read(UFSHC_HCS);
	hce = hc_read(UFSHC_HCE);
	is = hc_read(UFSHC_IS);
	ie = hc_read(UFSHC_IE);
	iacr = hc_read(UFSHC_UTRIACR);
	ahit = hc_read(UFSHC_AHIT);
	base = hc_read(UFSHC_UTRLBA);
	baseu = hc_read(UFSHC_UTRLBAU);
	db = hc_read(UFSHC_UTRLDBR);
	rsr = hc_read(UFSHC_UTRLRSR);
	cnr = hc_read(UFSHC_UTRLCNR);
	tm_base = hc_read(UFSHC_UTMRLBA);
	tm_baseu = hc_read(UFSHC_UTMRLBAU);
	tm_db = hc_read(UFSHC_UTMRLDBR);
	tm_rsr = hc_read(UFSHC_UTMRLRSR);
	hc_say("ufs: native: controller at %llx: CAP %08x (%u slots, 64-bit %s), VER %08x, HCDDID %08x, HCPMID %08x\n",
	    UFSHC_PHYS, cap, CAP_NUTRS(cap), (cap & CAP_64AS) ? "yes" : "no", ver, hc_read(UFSHC_HCDDID),
	    hc_read(UFSHC_HCPMID));
	hc_say("ufs: native: HCE %08x, HCS %08x, IS %08x, IE %08x, UTRIACR %08x, AHIT %08x\n", hce, hcs, is, ie, iacr, ahit);
	hc_say("ufs: native: transfer list %08x:%08x (the loader's note of UEFI's: %08x:%08x), doorbell %08x, run %08x, "
	    "completion %08x; task management list %08x:%08x, doorbell %08x, run %08x\n", baseu, base, loader->uefi_hi,
	    loader->uefi_lo, db, rsr, cnr, tm_baseu, tm_base, tm_db, tm_rsr);
	uefi_pa = (uint64_t)baseu << 32 | base;
	if (hci4 && ver >= 0x400 && ver < 0x500) {
		mem_cfg = hc_read(UFSHC_MEM_CFG);       /* (only read: 4.x's mode, legacy list or queues) */
	}

	if ((hce & 1) == 0) {
		no = "the controller is not enabled";
	} else if ((hcs & (HCS_DP | HCS_UTRLRDY)) != (HCS_DP | HCS_UTRLRDY)) {
		no = "no device present or the transfer list not ready";
	} else if ((rsr & 1) == 0) {
		no = "the transfer list is not running";
	} else if (ver < 0x200 || ver >= 0x500 || (ver >= 0x400 && !hci4)) {
		no = hci4 ? "a controller version other than 2.x, 3.x or 4.x" :
		    "a controller version other than 2.x or 3.x (ufs_hci4=1: 4.x as well, in its legacy single-doorbell mode)";
	} else if (ver >= 0x400 && (mem_cfg & MEM_CFG_MCQ) != 0) {
		no = "a UFSHCI 4.x controller in its multi-circular-queue mode (this driver drives the single-doorbell list)";
	} else if (CAP_NUTRS(cap) < SLOTS) {
		no = "fewer than 32 slots";
	} else if ((cap & CAP_64AS) == 0) {
		no = "no 64-bit addressing";
	} else if (is & IS_FATAL) {
		no = "an error status";
	} else if (base != loader->uefi_lo || baseu != loader->uefi_hi) {
		no = "the transfer list is not the one the loader noted as UEFI's";
	} else if (db != 0) {
		no = "a request in flight";
	} else if (pmap_valid_address(uefi_pa)) {
		no = "UEFI's transfer list is in memory this kernel manages";
	}
	if (hci4 && ver >= 0x400 && ver < 0x500) {
		hc_say("ufs: native: UFSHCI %x.%x (ufs_hci4=1): MEM_CFG %08x -- %s\n", ver >> 8, (ver >> 4) & 0xf, mem_cfg,
		    (mem_cfg & MEM_CFG_MCQ) ? "multi-circular-queue mode: not this driver's" : "the legacy single-doorbell list, as 3.x");
	}
	if (no == NULL) {
		/* UEFI's list and command descriptor (the page they are in), not cached here, only read */
		hc_uefi_map_pa = uefi_pa & ~(uint64_t)PAGE_MASK;
		hc_uefi_map_size = PAGE_SIZE;
		hc_uefi_map_va = ml_io_map_unmappable((vm_offset_t)hc_uefi_map_pa, PAGE_SIZE, VM_WIMG_WCOMB);
		hc_uefi_list = (volatile uint32_t *)(hc_uefi_map_va + (uefi_pa - hc_uefi_map_pa));
		hc_say("ufs: native: UEFI's slot 0: %08x %08x %08x %08x %08x %08x %08x %08x\n", hc_uefi_list[0], hc_uefi_list[1],
		    hc_uefi_list[2], hc_uefi_list[3], hc_uefi_list[4], hc_uefi_list[5], hc_uefi_list[6], hc_uefi_list[7]);
		hc_clean = hci4 != 0;
		no = hc_uefi_slot0_nudged(hci4 ? loader->nudge : NULL, uefi_upiu, &uefi_dw0);
		hc_say("ufs: native: UEFI's last command: UPIU %02x %02x %02x %02x, CDB %02x %02x %02x %02x %02x %02x %02x %02x "
		    "%02x %02x\n", uefi_upiu[0], uefi_upiu[1], uefi_upiu[2], uefi_upiu[3], uefi_upiu[16], uefi_upiu[17],
		    uefi_upiu[18], uefi_upiu[19], uefi_upiu[20], uefi_upiu[21], uefi_upiu[22], uefi_upiu[23], uefi_upiu[24],
		    uefi_upiu[25]);
	}
	if (no != NULL) {
		hc_say("ufs: native: not used: %s; the storage is read through the loader\n", no);
		return false;
	}
	if (only) {
		hc_say("ufs: native: as expected; ufs_native=2 asks for no more than this look\n");
		return false;
	}

	/* this kernel's list and command descriptors, in the loader's area; every slot TEST UNIT READY to begin with */
	area = ml_io_map_unmappable((vm_offset_t)(loader->area_pa & ~(uint64_t)PAGE_MASK),
	    (vm_size_t)round_page((loader->area_pa & PAGE_MASK) + loader->area_size), VM_WIMG_WCOMB) +
	    (vm_offset_t)(loader->area_pa & PAGE_MASK);
	hc_list_lo = (uint32_t)loader->area_pa;
	hc_list_hi = (uint32_t)(loader->area_pa >> 32);
	for (uint32_t i = 0; i < SLOTS; i++) {
		struct hc_slot *s = &hc_slots[i];
		struct hc_cmd c;

		s->number = i;
		s->utrd = (volatile uint32_t *)(area + 32 * i);
		s->ucd = (volatile uint32_t *)(area + loader->ucd_offset + i * loader->ucd_size);
		s->ucd_pa = loader->area_pa + loader->ucd_offset + i * loader->ucd_size;
		if (i >= 1 && i <= slots) {
			vm_offset_t data = 0;

			if (kmem_alloc_contig(kernel_map, &data, round_page(hc_slot_buffer), PAGE_MASK, 0, 0,
			    KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
				hc_say("ufs: native: not used: no memory for the slots' buffers\n");
				return false;
			}
			s->data = (uint8_t *)data;
			s->data_pa = kvtophys(data);
			FlushPoC_DcacheRegion(data, hc_slot_buffer);
		}
		hc_make_tur(&c, 0, (uint8_t)i);
		if (hc_place(s, &c, 0) != 0) {
			hc_say("ufs: native: not used: slot %u would not take its TEST UNIT READY\n", i);
			return false;
		}
	}
	/* (core8) on a 4.x host: the SMMU must let the controller reach these buffers and the loader's area as they are */
	if (hci4 && ver >= 0x400) {
		struct hc_range r[SLOTS + 1];
		uint32_t nr = 0;
		const char *smmu;

		r[nr].pa = loader->area_pa;
		r[nr++].len = loader->area_size;
		for (uint32_t i = 1; i <= slots; i++) {
			r[nr].pa = hc_slots[i].data_pa;
			r[nr++].len = hc_slot_buffer;
		}
		smmu = hc_smmu_check(r, nr);
		if (smmu != NULL) {
			hc_say("ufs: native: not used: %s; the storage is read through the loader\n", smmu);
			return false;
		}
	}
	/* boot-arg ufs_native_spin=US: how long a waiter looks at its slot before it sleeps, at most 5000 (default 40) */
	PE_parse_boot_argn("ufs_native_spin", &hc_spin_us, sizeof(hc_spin_us));
	if (hc_spin_us > 5000) {
		hc_spin_us = 5000;
	}
	{
		thread_t th;

		if (kernel_thread_start(hc_poller, NULL, &th) != KERN_SUCCESS) {
			hc_say("ufs: native: not used: no poller thread\n");
			return false;
		}
		thread_deallocate(th);
	}
	hc_nslots = slots;
	hc_free = (uint32_t)(((1ULL << (slots + 1)) - 1) & ~1ULL);       /* slots 1..n */
	hc_usable = true;
	hc_say("ufs: native: usable: a list of %u slots at %llx (the loader's), reads in %u of them, %u KB each (the logical units reads may go to are set by board/ufs.c)%s\n",
	    SLOTS, loader->area_pa, slots, hc_slot_buffer >> 10, hc_leave ? "; ufs_native_leave=1: the list is left in "
	    "at the end, for the loader to take back" : "");
	return true;
}

/*
 * Before the kernel gives the phone back to the loader (loader_return, the other processors
 * already stopped): nothing more is sent, what is in flight is waited for, UEFI's list put back.
 * No locks (a stopped processor may hold one).
 */
void
hakios_ufs_quiesce(void)
{
	struct hc_put_back_result r;

	if (hc_kept_count != 0) {
		hc_say_late("ufs: native: what happened in this run, again:\n");
		for (uint32_t i = hc_kept_count > KEPT_LINES ? hc_kept_count - KEPT_LINES : 0; i < hc_kept_count; i++) {
			const char *line = hc_kept[i % KEPT_LINES];

			hc_say_late("> %s%s", line, line[0] != 0 && line[strlen(line) - 1] == '\n' ? "" : "...\n");
		}
	}
	if (!hc_usable) {
		return;
	}
	hc_closed = true;
	hakios_barrier();
	hc_say_late("ufs: native: at the end: entered with doorbell %08x, %u reads of this kernel's in flight, its list %s\n",
	    hc_read(UFSHC_UTRLDBR), hc_in_flight, hc_in ? "in" : "out");
	if (!hc_in && hc_read(UFSHC_UTRLBA) == hc_loader.uefi_lo && hc_read(UFSHC_UTRLBAU) == hc_loader.uefi_hi &&
	    (hc_read(UFSHC_UTRLRSR) & 1)) {
		hc_say_late("ufs: native: at the end: UEFI's list is in (doorbell %08x)\n", hc_read(UFSHC_UTRLDBR));
		hc_report("at the end", true);
		return;
	}
	hc_sleep_end();
	hc_in = false;
	if (hc_leave) {
		hc_say_late("ufs: native: at the end: this kernel's list LEFT IN for the loader to take back "
		    "(ufs_native_leave=1; doorbell %08x)\n", hc_read(UFSHC_UTRLDBR));
		hc_report("at the end", true);
		return;
	}
	hc_put_back(&r);
	hc_put_back_print("at the end", &r, true);
	hc_report("at the end", true);
}
