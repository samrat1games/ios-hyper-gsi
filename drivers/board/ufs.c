/*
 * The phone's storage: one block device and one character device for every GPT partition of its
 * UFS (/dev/ufs_NAME and /dev/rufs_NAME, NAME as the partition table has it). Read only, but for
 * the one place the data of Darwin lives (ufs_write=1, below).
 *
 * There is no UFS driver here, and none is needed. UEFI never exits on this port: Qualcomm's own
 * UFS driver (UFSDxe) has brought up the controller, its PHY, its clocks and power, and stays
 * resident, and xnuloader keeps serving the kernel from core 0 while the kernel runs on another
 * core (it already does for the battery). So with ufs=2 on its command line the loader publishes a
 * page (ufs_shared_pa=) with the table of partitions, a request and an answer, and a buffer; this
 * driver writes a request -- which partition, which blocks -- and core 0 reads them with that
 * driver's ReadBlocks into the buffer (xnuloader/loader.c, block_poll). Nothing in this kernel
 * touches the storage controller.
 *
 * Read only wherever a write could do harm, by construction. The block devices never write: the
 * strategy routine refuses, so no filesystem mounted from one can write, and opening one for
 * writing is refused. With ufs_write=1 one character device alone takes writes -- /dev/rufs_darwin,
 * the port's own partition -- and in it only whole blocks from UFS_WRITE_FIRST on, past the Darwin
 * volume and both cryptexes that the build writes from the computer (tools/darwin-write.py); that
 * is where the data volume of Darwin is kept between runs (userland/src/var_store.c). The partition
 * has to be the one the port was set up with (its name, size, place and logical unit here; its
 * GUIDs as well on the loader's side), and the loader refuses the same things over again and reads
 * every write back before it answers. Without ufs_write=1 nothing writes at all.
 *
 * One request at a time (the page has one), so requests are serialized by a mutex and split into
 * pieces of the buffer's size. The kernel writes only the request's cache lines and core 0 only
 * the answer's (see the loader), both through a mapping that does not cache here, so neither side
 * ever overwrites the other's. The data buffer, which only core 0's reads fill, is mapped cacheable
 * and the part of it an answer covers is invalidated here before it is copied out.
 *
 * ufs_check=1 reads, once at start, the partitions there are images of in the ROM's
 * firmware-update/ (bluetooth, xbl, tz, ...) through the same path and prints an FNV-1a hash of
 * as many bytes as each image has: tools/ufs-survey.py compares those with the images and with
 * what the loader read itself before the kernel started.
 */
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/thread.h>
#include <kern/thread_call.h>
#include <os/atomic_private.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <mach/vm_param.h>
#include <miscfs/devfs/devfs.h>
#include <pexpert/pexpert.h>
#include <sys/buf.h>
#include <sys/conf.h>
#include <sys/disk.h>
#include <sys/errno.h>
#include <sys/systm.h>
#include <sys/proc.h>
#include <sys/sysctl.h>
#include <sys/uio.h>
#include <sys/board/input.h>
#include <libkern/crc.h>
#include <vm/memory_types.h>
#include "kernel.h"
#include "ufshc.h"

#include "board.h"             /* storage { }: the one partition a write may reach */

/* the page the loader publishes: the same layout as struct loader_block in xnuloader/loader.c */
#define BLOCK_MAGIC        0x4b434f4c42574452ULL       /* "RDWBLOCK" */
#define BLOCK_VERSION      3
#define BLOCK_MAX_PARTS    192     /* (popsicle: 154 partitions + 6 units + the DSU image did not fit in 160) */
#define BLOCK_MAX_UNITS    16
#define BLOCK_PART_UNIT    1u                          /* a whole logical unit, not a partition */
#define BLOCK_PART_DSU     2u                          /* the DSU image (popsicle: it is darwin) */
#define BLOCK_PART_RAW_GPT 4u                          /* GPT slice on raw UEFI Block I/O */
#define BLOCK_OP_READ      0u
#define BLOCK_OP_WRITE     1u

/*
 * Where a write may go, and nowhere else: darwin, the port's own 20 GiB at the end of logical
 * unit 0, and in it only past what the build puts there from the computer -- the Darwin volume
 * and the cryptexes behind it. Which partition that is on a phone, and from which block, is the
 * board file's storage { } (board/board.h); a board that names none takes no write at all. The loader
 * keeps the same bounds from the same file, and the GUIDs of the partition besides
 * (arch/arm64/boot/src/own_partition.c).
 */
#define UFS_OWN            (hakios_board() != NULL && hakios_board()->storage.blocks != 0)
#define UFS_WRITE_FIRST    (UFS_OWN ? hakios_board()->storage.write_first : UINT64_MAX)        /* darwin's blocks of 4096 */
#define UFS_DARWIN_FIRST   (UFS_OWN ? hakios_board()->storage.first_lba : UINT64_MAX)          /* its first LBA on the unit, as the GPT has it */
#define UFS_DARWIN_BLOCKS  (UFS_OWN ? hakios_board()->storage.blocks : 0)

struct loader_block_part {
	char name[36];
	uint32_t block_size;
	uint64_t blocks;
	uint64_t start_lba;            /* where it begins on its unit, in the unit's blocks */
	uint16_t unit;                 /* the unit it is on, its number among the units; 0xffff: not known */
	uint8_t lun;                   /* a unit's logical unit number as its device path says; 0xff: it does not */
	uint8_t flags;                 /* BLOCK_PART_UNIT */
	uint32_t reserved;
};

struct loader_block {
	uint64_t magic;
	uint32_t version, size;
	uint32_t parts, buffer_size;
	uint64_t buffer_pa;
	/*
	 * Which partition the loader will take writes for this run (its index plus one; 0: none) and
	 * from which of its blocks. They sit in what was padding, so the page is the size and the
	 * version it was and one phone goes on being shared: a loader built before writes existed
	 * leaves them zero, which is no write, and a kernel built before them leaves ask.op zero,
	 * which is a read.
	 */
	uint32_t write_part_plus_one;
	uint32_t write_reserved;
	uint64_t write_first;
	struct {
		volatile uint32_t request;
		uint32_t part;
		uint64_t lba, count;
		uint32_t op;                   /* BLOCK_OP_READ, BLOCK_OP_WRITE */
		uint32_t reserved;
	} ask __attribute__((aligned(128)));
	struct {
		volatile uint32_t answered;
		uint32_t reserved;
		int64_t status;
		uint64_t served, failed, bytes, ticks;
	} answer __attribute__((aligned(128)));
	struct loader_block_part part[BLOCK_MAX_PARTS] __attribute__((aligned(128)));
	/* the loader's offer of an area for this kernel's own transfer request list, and UEFI's list */
	struct {
		uint64_t hc_pa;
		uint64_t area_pa;
		uint32_t area_size, ucd_offset, ucd_size, slots;
		uint32_t uefi_utrlba, uefi_utrlbau;
	} native __attribute__((aligned(128)));
	struct {
		volatile uint32_t take_back;   /* the loader's: it takes the controller back, send nothing more */
	} loader_native __attribute__((aligned(128)));
	struct {
		volatile uint32_t list_in;     /* this kernel's: its list is in */
		uint32_t switched_in, switched_out;
		volatile uint32_t cnr_at_switch;       /* UTRLCNR when its list went in (for the loader's take-back) */
	} kernel_native __attribute__((aligned(128)));
};

_Static_assert(__builtin_offsetof(struct loader_block, ask) == 128,
    "the loader's page must stay the size it was: what is before ask has to fit in its padding");

#define UFS_PAGE           0x4000UL
#define UFS_TIMEOUT_MS     20000        /* core 0 answers in well under a second; this is for a dead loader */

static volatile struct loader_block *ufs_page;
static uint8_t *ufs_buffer;             /* the loader's data buffer: filled by it for a read, here for a write */
static uint32_t ufs_buffer_size, ufs_parts, ufs_seq;
static volatile bool ufs_closing;      /* the run is ending: nothing more is asked of the loader */
static volatile bool ufs_asking;       /* a request is about to be raised, or raised and not answered (see hakios_ufs_close) */
static uint32_t ufs_bsize[BLOCK_MAX_PARTS];   /* the block size each device is counted in (spec_open sets 512) */
static int ufs_bmajor = -1, ufs_cmajor = -1;
static bool ufs_ready, ufs_dead;
static uint64_t ufs_requests, ufs_errors, ufs_bytes, ufs_wait_us;
static uint64_t ufs_async, ufs_async_inline, ufs_queue_most;  /* requests that do not wait (ufs_workers) */
static uint64_t ufs_copy_us;                    /* copying out of the loader's buffer */
static uint64_t ufs_small, ufs_medium, ufs_large; /* requests of <= 4 KB, <= 64 KB, more */
static uint64_t ufs_sequential;                 /* requests that start where the one before ended */
static uint32_t ufs_last_part = ~0u;
static uint64_t ufs_last_end;

/*
 * This kernel's own UFS driver (board/ufshc.c), with ufs_native=1: each partition's logical
 * unit and where it begins there, in bytes; reads go that way unless it fails, and then through
 * the loader again. While its list is in the controller the loader is asked for nothing.
 */
static uint8_t ufs_lun[BLOCK_MAX_PARTS];         /* 0xff: not known, read through the loader */
static uint64_t ufs_lun_offset[BLOCK_MAX_PARTS];
static bool ufs_native_mapped;
static uint32_t ufs_native_luns;                /* how many units are mapped (LUN 0..n-1) */
static volatile bool ufs_native_on;
static uint64_t ufs_native_fallbacks, ufs_mailbox_refused;

/*
 * (core8 stage 1, 2026-12-18) ufs_hci4=1, with ufs_native=1: this kernel's own driver on a UFSHCI 4.x host as well --
 * SM8850's is 4.0, which board/ufshc.c refused ("a controller version other than 2.x or 3.x", popsicle 11-23) -- so long
 * as UEFI drives it through the legacy single-doorbell list (its MEM_CFG says so; ufshc.c looks), and the DSU image read
 * through its extents. On popsicle the DSU image is darwin, the system volume and /private/var's store at once, and the
 * loader lists it with no unit (its blocks are wherever its extents in userdata put them): with ufs_native=1 alone its
 * reads would have had no way at all while this kernel's list is in (the loader refuses then, rightly). So:
 *
 *   - the extents are this kernel's own reading of Android's lp_metadata in the metadata partition, found as the
 *     loader's dsu_place.c finds it (a geometry block at a 4 KB boundary, then the header and the tables) and read
 *     through the loader, before this kernel's list goes in; taken only if every copy there agrees, every extent is
 *     linear, on block device 0 and inside userdata, and they add up to the loader's entry for the image;
 *   - the image's reads then go to userdata's logical unit, piece by piece as the extents cut them;
 *   - with ufs_native_check=1 the image is read both ways and compared -- its first 64 MB and 64 KB across up to 256
 *     of the seams between extents, besides what the check reads of darwin anyway -- and the run goes back to the
 *     loader, having written nothing (nothing of this file writes without ufs_write=1, which a check run leaves out);
 *   - a DSU image that cannot be mapped keeps this kernel's list out altogether: through the loader, as without it.
 *
 * Writes stay the loader's (ufs_write: the list goes out for them, as it always did). ufs_hci4_wait=S: S seconds
 * (default 25) before this kernel's list first goes in -- core 0 keeps UEFI's interrupts for its first 24 s of a run
 * (othercore.c NOTE_SECONDS), and a timer of UEFI's must not find another list in the controller.
 */
static uint32_t ufs_hci4;
static uint32_t ufs_hci4_wait = 25;
#define UFS_DSU_MAX_EXTENTS 65536               /* as the loader's DSU_MAX_EXTENTS */
#define UFS_LP_GEOMETRY     0x616c4467u         /* liblp's geometry block, then 4 KB on its header */
#define UFS_LP_HEADER       0x414c5030u
struct ufs_dsu_extent {
	uint64_t image_at;                      /* where it begins in the image, in bytes */
	uint64_t unit_at;                       /* ... and on userdata's logical unit */
	uint64_t len;
};
struct ufs_lp_extent {
	uint64_t sector, count;                 /* in userdata, 512-byte sectors, as liblp has them */
};
static struct ufs_dsu_extent *ufs_dsu_ext;
static uint32_t ufs_dsu_n;
static uint32_t ufs_dsu_part = BLOCK_MAX_PARTS; /* the loader's entry for the DSU image (BLOCK_PART_DSU) */
static uint64_t ufs_dsu_bytes;
static uint8_t ufs_dsu_lun = 0xff;
static bool ufs_dsu_native;                     /* its reads go through the extents, this kernel's own way */

/*
 * (core8 stage 2, 2026-12-18) Writes of this kernel's own, every one default off, each its own boot-arg, all on top of
 * ufs_native=1 ufs_hci4=1 and the DSU image mapped through its extents (stage 1):
 *
 *   ufs_nw=1    dry run: every write still goes through the loader, as without it; for each, the native write a
 *               ufs_nwr=1 run would make is computed -- its pieces, cut by the extents, as LUN and blocks -- put through
 *               board/ufshc.c's whitelist against the windows that run would have, and said (the first ones, then
 *               counted). Nothing is written natively.
 *   ufs_nw=2    shadow: every write goes through the loader, its CRC kept; when this kernel's list is back in (the
 *               writing over: the last close of /dev/rufs_darwin, or 2 s without a write), each range is read back
 *               natively through the extents and its CRC compared. Nothing is written natively.
 *   ufs_nwr=1   real native writes, of exactly what the loader writes today and nowhere else: the DSU image (darwin)
 *               from the loader's write_first on -- the /private/var store (var_flash=ufs, var_store's saver) -- on
 *               userdata's unit, through windows made from the same strict extents (whole 4096-byte blocks, no two
 *               extents overlapping on the unit, all inside userdata, none below write_first: the system volume is
 *               never in one). Each request: WRITE(10) with force unit access piece by piece, SYNCHRONIZE CACHE, then
 *               read back natively and compared byte for byte (the loader's darwin writes do write, flush, read back,
 *               CRC: ufs_service.c). One that fails turns native writes off for the run (through the loader again, or
 *               -- ufs_own=1 -- refused).
 *   ufs_own=1   the controller this kernel's for the run: nothing through the loader's mailbox at all, from the start
 *               (needed with cpus=8, where nobody serves it): the units told by their GPTs read natively against the
 *               loader's table, the DSU image's metadata read natively, no fallback to the loader on a failed read, no
 *               list out for a write (a write without ufs_nwr=1 is refused: EROFS). If any of it fails: through the
 *               loader if someone serves it (bootcpu=N, N != 0), else back to the loader at once (loader_return), saying
 *               why -- never a run with no storage.
 *   ufs_klog=1  the UFS log window: the live log (loader_live's head and ring, as the loader would get them) written
 *               every ufs_klog_secs (default 5) into the menu partition boot_b, bytes 88..90 MiB (after the bundle --
 *               at most 88 MiB -- before the loader's note at 92 MiB; boot_b's AVB hash covers its first 3.14 MiB
 *               only), changed blocks only, header last, flushed; so a run on eight cores that hangs leaves its log.
 *               Taken only if those 2 MiB read now are all zero or all this format's. The previous run's is kept for
 *               kern.hakios.ufs_klog_prev and its end said. ufs_klog=2: the same looked at and computed, never written.
 *               Read from HyperOS: dd if=/dev/block/by-name/boot_b bs=1M skip=88 count=2 | strings
 */
/* (core8) printf goes to the message buffer alone, which the PC sees only after the run: these lines to the log it follows too */
extern void loader_log_line(const char *line);
#define ufs_say(...) do { char say_[512]; printf(__VA_ARGS__); snprintf(say_, sizeof(say_), __VA_ARGS__); loader_log_line(say_); } while (0)
static uint32_t ufs_nw, ufs_nwr, ufs_own, ufs_klog, ufs_klog_secs = 5, ufs_c8;   /* (ufs_c8: boot-arg c8=, see hakios_ufs_init) */
static bool ufs_nwr_on, ufs_own_on, ufs_poller = true;
static struct ufshc_window *ufs_plan;            /* the var store's windows, as a ufs_nwr=1 run has them (sorted) */
static uint32_t ufs_plan_n;
static uint64_t ufs_nw_planned, ufs_nw_pieces, ufs_nw_refused, ufs_nw_native, ufs_nw_native_bytes, ufs_nw_bad;
#define UFS_SHADOW_MAX  8192
struct ufs_shadow {
	uint64_t offset, len;
	uint32_t crc;
	bool stale;                             /* a later write covered some of it */
};
static struct ufs_shadow *ufs_shadow;
static uint32_t ufs_shadow_n;
static uint64_t ufs_shadow_dropped, ufs_shadow_checked, ufs_shadow_bad, ufs_shadow_bytes;
static uint64_t ufs_own_read_errors, ufs_own_refused;
static thread_call_t ufs_restore_call;          /* the list back in after 2 s without a write (ufs_hci4) */

static LCK_GRP_DECLARE(ufs_lck_grp, "hakios-ufs");
static LCK_MTX_DECLARE(ufs_lock, &ufs_lck_grp);
/* One writer at a time; never held while the mailbox is, nor while user memory is touched. */
static LCK_MTX_DECLARE(ufs_write_mtx, &ufs_lck_grp);

/*
 * Saving the data volume without being asked (userland/src/var_store.c).
 *
 * The volume is packed and written by a program, not by this kernel, so the kernel's part is to
 * say when and to let only one program at a time do it:
 *
 *   kern.hakios.var_save   the handshake. The saver writes VAR_SAVE_IDLE when it starts and is
 *                           then the one that will be asked; on the orderly way back to the loader
 *                           (loader_return_after expired, or "bench stop") the kernel writes
 *                           VAR_SAVE_WANTED and waits, and the saver writes VAR_SAVE_DONE when the
 *                           volume is in the flash. Nobody registered: nothing is asked and
 *                           nothing waited for, so a run without a saver returns as it always did.
 *                           A panic does not come this way at all -- there is no program left to
 *                           ask -- and then the store simply keeps what it had.
 *   kern.hakios.var_busy   the claim. A write to /dev/rufs_darwin is refused unless the writer
 *                           holds it, so two savers cannot interleave into one slot. It is held by
 *                           process number, and a claimant may take it from a process that is gone
 *                           (a saver killed in the middle leaves no lock behind for the rest of the
 *                           run). What the one that was killed half-wrote is not lost either: the
 *                           slot it was writing is not the one holding the newest good archive.
 */
#define VAR_SAVE_NONE      0
#define VAR_SAVE_IDLE      1
#define VAR_SAVE_WANTED    2
#define VAR_SAVE_DONE      3
#define VAR_SAVE_MS        20000        /* at most this long on the way out (var_save_ms=N) */

static volatile int ufs_var_save = VAR_SAVE_NONE;
static int ufs_var_busy_pid;

/* ufs_write=1 and the one partition it is for: everything else answers EROFS as it always did */
static int ufs_write_part = -1;
static uint64_t ufs_write_first = UINT64_MAX;   /* (popsicle) the first block a write may reach: the board's, or the loader's for the DSU */
static volatile bool ufs_write_busy;            /* a write of ours has this kernel's list out: not a failure */
static bool ufs_write_out, ufs_write_was_native;        /* the list is out for writing, and was in before */
static uint64_t ufs_writes, ufs_write_bytes, ufs_write_errors, ufs_write_refused;

SYSCTL_DECL(_kern_hakios);
SYSCTL_QUAD(_kern_hakios, OID_AUTO, ufs_requests, CTLFLAG_RD | CTLFLAG_LOCKED, &ufs_requests,
    "requests the phone's storage has answered through the loader");
SYSCTL_QUAD(_kern_hakios, OID_AUTO, ufs_errors, CTLFLAG_RD | CTLFLAG_LOCKED, &ufs_errors,
    "requests the phone's storage has refused or not answered");
SYSCTL_QUAD(_kern_hakios, OID_AUTO, ufs_bytes, CTLFLAG_RD | CTLFLAG_LOCKED, &ufs_bytes,
    "bytes read from the phone's storage");
SYSCTL_QUAD(_kern_hakios, OID_AUTO, ufs_wait_us, CTLFLAG_RD | CTLFLAG_LOCKED, &ufs_wait_us,
    "microseconds spent waiting for core 0's answers");
SYSCTL_QUAD(_kern_hakios, OID_AUTO, ufs_copy_us, CTLFLAG_RD | CTLFLAG_LOCKED, &ufs_copy_us,
    "microseconds spent copying out of the loader's buffer");
SYSCTL_QUAD(_kern_hakios, OID_AUTO, ufs_writes, CTLFLAG_RD | CTLFLAG_LOCKED, &ufs_writes,
    "requests written into darwin and read back by the loader");
SYSCTL_QUAD(_kern_hakios, OID_AUTO, ufs_write_bytes, CTLFLAG_RD | CTLFLAG_LOCKED, &ufs_write_bytes,
    "bytes written into darwin");
SYSCTL_QUAD(_kern_hakios, OID_AUTO, ufs_write_errors, CTLFLAG_RD | CTLFLAG_LOCKED, &ufs_write_errors,
    "writes the loader refused or did not finish");
SYSCTL_QUAD(_kern_hakios, OID_AUTO, ufs_write_refused, CTLFLAG_RD | CTLFLAG_LOCKED, &ufs_write_refused,
    "writes refused here: not darwin, or not past what the build writes");

/* The handshake: 1 to register as the saver, 3 to say the volume is in the flash. 2 is the kernel's. */
static int
ufs_sysctl_var_save(__unused struct sysctl_oid *oidp, __unused void *arg1, __unused int arg2, struct sysctl_req *req)
{
	int value = ufs_var_save, error;

	error = sysctl_io_number(req, value, sizeof(value), &value, NULL);
	if (error != 0 || req->newptr == 0) {
		return error;
	}
	if (value == VAR_SAVE_IDLE && ufs_var_save != VAR_SAVE_WANTED) {
		ufs_var_save = VAR_SAVE_IDLE;           /* a saver is there; it is the one that will be asked */
	} else if (value == VAR_SAVE_DONE && ufs_var_save == VAR_SAVE_WANTED) {
		ufs_var_save = VAR_SAVE_DONE;           /* and it has finished: the way out may go on */
	} else if (value == VAR_SAVE_NONE) {
		ufs_var_save = VAR_SAVE_NONE;
	} else {
		return EINVAL;
	}
	return 0;
}

SYSCTL_PROC(_kern_hakios, OID_AUTO, var_save, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, NULL, 0,
    ufs_sysctl_var_save, "I", "the data volume's saver: 1 registers, 2 is the kernel asking, 3 is done");

/* The claim on the store: 1 takes it, 0 gives it back; reading says which process holds it. */
static int
ufs_sysctl_var_busy(__unused struct sysctl_oid *oidp, __unused void *arg1, __unused int arg2, struct sysctl_req *req)
{
	int value = ufs_var_busy_pid, error, me = proc_selfpid();

	error = sysctl_io_number(req, value, sizeof(value), &value, NULL);
	if (error != 0 || req->newptr == 0) {
		return error;
	}
	lck_mtx_lock(&ufs_write_mtx);
	if (value == 1) {
		if (ufs_var_busy_pid != 0 && ufs_var_busy_pid != me) {
			proc_t held = proc_find(ufs_var_busy_pid);

			if (held != NULL) {
				proc_rele(held);
				lck_mtx_unlock(&ufs_write_mtx);
				return EBUSY;   /* another saver has it and is alive: one at a time */
			}
			printf("var_store: the claim on the store was left by process %d, which is gone\n",
			    ufs_var_busy_pid);
		}
		ufs_var_busy_pid = me;
	} else if (value == 0) {
		if (ufs_var_busy_pid == me || ufs_var_busy_pid == 0) {
			ufs_var_busy_pid = 0;
		} else {
			error = EPERM;
		}
	} else {
		error = EINVAL;
	}
	lck_mtx_unlock(&ufs_write_mtx);
	return error;
}

SYSCTL_PROC(_kern_hakios, OID_AUTO, var_busy, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, NULL, 0,
    ufs_sysctl_var_busy, "I", "the claim a writer of /dev/rufs_darwin must hold: 1 takes it, 0 gives it back");

/* what was stored so far is stored, and seen by core 0, before what follows (the loader reads the page there) */
static inline void
ufs_barrier(void)
{
#if defined(__arm64__) || defined(__aarch64__)
	__asm__ volatile ("dmb sy" ::: "memory");
#else
	__asm__ volatile ("" ::: "memory");     /* (the host tests on another processor) */
#endif
}

/*
 * What the page says of its buffer and its partitions is divided by and counted with in every request.
 * Why a page is not one to use, or NULL: a buffer that is not whole blocks, a partition whose block
 * size is not a power of two that fits the buffer, whose size in bytes is more than 64 bits hold, or
 * whose name has no end.
 */
static const char *
ufs_page_wrong(void)
{
	uint32_t buffer = ufs_page->buffer_size;

	if (ufs_page->buffer_pa == 0 || buffer < 4096 || buffer % 4096 != 0) {
		return "its buffer is not whole blocks of 4096 bytes";
	}
	for (uint32_t i = 0; i < ufs_page->parts; i++) {
		uint32_t bs = ufs_page->part[i].block_size;

		if (bs < 512 || bs > buffer || (bs & (bs - 1)) != 0) {
			return "a partition's block size is not a power of two from 512 up to the buffer's size";
		}
		if (ufs_page->part[i].blocks > UINT64_MAX / bs) {
			return "a partition's size in bytes is more than 64 bits hold";
		}
		if (memchr((const void *)ufs_page->part[i].name, 0, sizeof(ufs_page->part[i].name)) == NULL) {
			return "a partition's name has no end";
		}
	}
	return NULL;
}

/*
 * Native blocks [lba, lba + count) of partition part, one request of at most the buffer's size:
 * read into dst, or, with src, written from there. Called with ufs_lock held.
 */
static int ufs_request_raw(uint32_t op, uint32_t part, uint64_t lba, uint64_t count, uint8_t *dst, const uint8_t *src);
extern void hakios_scm_serialize(bool enter);   /* mpss.c: one TrustZone call at a time */

/*
 * (popsicle, 2026-11-26) A request and a TrustZone call of ours never at the same time: with the system image read from
 * the storage (root_apfs=ufs_darwin) core 0's UEFI driver was busy all through the modem's and the audio DSP's start, and
 * both failed (modem PAS auth -3145799, DSP step 7 RPMh) -- never seen in a boot from RAM. Boot-arg ufs_scm=0: not.
 */
static int
ufs_request(uint32_t op, uint32_t part, uint64_t lba, uint64_t count, uint8_t *dst, const uint8_t *src)
{
	static int with_scm = -1;
	int r, arg = 1;

	if (ufs_own_on) {
		/* (core8, ufs_own=1) nothing through the loader's mailbox, whoever asks: nobody may be there to answer */
		ufs_own_refused++;
		return ENXIO;
	}
	if (with_scm < 0) {
		with_scm = !(PE_parse_boot_argn("ufs_scm", &arg, sizeof(arg)) && arg == 0);
		printf("ufs: requests %s the TrustZone lock (ufs_scm=%d)\n", with_scm ? "take" : "do not take", with_scm);
	}
	if (!with_scm) {
		return ufs_request_raw(op, part, lba, count, dst, src);
	}
	hakios_scm_serialize(true);
	r = ufs_request_raw(op, part, lba, count, dst, src);
	hakios_scm_serialize(false);
	return r;
}

static int
ufs_request_raw(uint32_t op, uint32_t part, uint64_t lba, uint64_t count, uint8_t *dst, const uint8_t *src)
{
	uint64_t bytes = count * ufs_page->part[part].block_size, started, waited_ms = 0;
	uint32_t seq = ++ufs_seq;
	int64_t status;

	if (ufs_dead || ufs_closing) {
		return EIO;
	}
	if (op == BLOCK_OP_READ) {
		if (part == ufs_last_part && lba == ufs_last_end) {
			ufs_sequential++;
		}
		ufs_last_part = part;
		ufs_last_end = lba + count;
	} else {
		/*
		 * The data into the buffer and out of this core's cache before the request is raised:
		 * core 0 drops its own lines of the buffer and hands it to UEFI's driver.
		 */
		memcpy(ufs_buffer, src, (size_t)bytes);
		FlushPoC_DcacheRegion((vm_offset_t)ufs_buffer, (size_t)bytes);
		ufs_last_part = ~0u;
	}
	ufs_page->ask.part = part;
	ufs_page->ask.lba = lba;
	ufs_page->ask.count = count;
	ufs_page->ask.op = op;
	/*
	 * The run may have begun to end since ufs_closing was looked at above -- a write's bytes
	 * were being copied into the buffer meanwhile -- and hakios_ufs_close, having found nothing
	 * asked, may be on its way back to the loader already: a request raised now would be
	 * served after the kernel is gone (in the next run, from a buffer the loader has filled with
	 * its own reads by then: a write of whatever is in it). So this says it is asking first, and
	 * looks again after: the closing side says it is closing first and looks at this after, and
	 * with a barrier between on both sides, one of the two sees the other.
	 */
	ufs_asking = true;
	ufs_barrier();
	if (ufs_closing) {
		ufs_asking = false;
		return EIO;
	}
	ufs_page->ask.request = seq;
	ufs_barrier();

	started = mach_absolute_time();
	while (ufs_page->answer.answered != seq) {
		/* spin briefly for a quick answer, then sleep a millisecond at a time */
		uint64_t us;

		absolutetime_to_nanoseconds(mach_absolute_time() - started, &us);
		us /= 1000;
		if (us < 2000) {
			/* the answer to a small request comes in tens of microseconds: look often */
			__builtin_arm_yield();
			continue;
		}
		IOSleep(1);
		if (++waited_ms > UFS_TIMEOUT_MS) {
			/* no answer: the loader is gone or stuck; nothing more is asked of it */
			printf("ufs: no answer from the loader to request %u in %u s: the storage is off from now on\n",
			    seq, UFS_TIMEOUT_MS / 1000);
			ufs_dead = true;
			ufs_errors++;
			ufs_asking = false;     /* (what is not answered is still waited for: request != answered) */
			return EIO;
		}
	}
	ufs_asking = false;
	ufs_barrier();
	{
		uint64_t ns;

		absolutetime_to_nanoseconds(mach_absolute_time() - started, &ns);
		ufs_wait_us += ns / 1000;
	}
	status = ufs_page->answer.status;
	if (status != 0) {
		printf("ufs: %s: blocks %llu..%llu: the loader's %s failed (status %llx)\n",
		    ufs_page->part[part].name, lba, lba + count - 1,
		    op == BLOCK_OP_WRITE ? "write" : "read", (uint64_t)status);
		ufs_errors++;
		return EIO;
	}
	if (op == BLOCK_OP_WRITE) {
		/* the loader has read the blocks back and found them the same */
		ufs_writes++;
		ufs_write_bytes += bytes;
		return 0;
	}
	started = mach_absolute_time();
	/*
	 * The buffer is mapped cacheable here (copying out of an uncached mapping went at 870 MB/s,
	 * as slow as the storage itself). Core 0 cleans and invalidates it after every read, and this
	 * side only ever fills it for a write of its own and cleans its lines then; whatever this
	 * core may still hold of an earlier request -- a line brought in by a prefetch, say -- goes
	 * before the copy.
	 */
	FlushPoC_DcacheRegion((vm_offset_t)ufs_buffer, (size_t)bytes);
	memcpy(dst, ufs_buffer, (size_t)bytes);
	{
		uint64_t ns;

		absolutetime_to_nanoseconds(mach_absolute_time() - started, &ns);
		ufs_copy_us += ns / 1000;
	}
	ufs_requests++;
	ufs_bytes += bytes;
	if (bytes <= 4096) {
		ufs_small++;
	} else if (bytes <= 65536) {
		ufs_medium++;
	} else {
		ufs_large++;
	}
	return 0;
}

/* One of this driver's devices (block or character): a request to it costs tens of microseconds */
bool
hakios_ufs_dev(dev_t dev)
{
	return ufs_ready && ((ufs_bmajor >= 0 && major(dev) == ufs_bmajor) ||
	       (ufs_cmajor >= 0 && major(dev) == ufs_cmajor));
}

/*
 * Where the time of reading the storage went, so far: waiting for core 0's answer (of which
 * the loader's own clock says how long ReadBlocks itself took) and copying out of its buffer.
 */
void
hakios_ufs_report(const char *when)
{
	uint64_t loader_ns = 0;

	if (!ufs_ready) {
		return;
	}
	ufshc_report(when);
	absolutetime_to_nanoseconds(ufs_page->answer.ticks, &loader_ns);
	printf("ufs: %s: %llu requests (%llu of 4 KB or less, %llu to 64 KB, %llu more; %llu right after "
	    "the one before), %llu errors, %llu bytes; waiting %llu ms, of it in ReadBlocks %llu ms; "
	    "copying %llu ms\n", when, ufs_requests, ufs_small, ufs_medium, ufs_large, ufs_sequential,
	    ufs_errors, ufs_bytes, ufs_wait_us / 1000, loader_ns / 1000000, ufs_copy_us / 1000);
	if (ufs_async != 0 || ufs_async_inline != 0) {
		printf("ufs: %s: %llu requests that do not wait served by this driver's threads (%llu waiting at most), %llu in the "
		    "thread that asked, the queue full\n", when, ufs_async, ufs_queue_most, ufs_async_inline);
	}
	if (ufs_write_part >= 0 || ufs_writes != 0 || ufs_write_refused != 0) {
		printf("ufs: %s: %llu writes into darwin, %llu bytes, read back by the loader; %llu did not "
		    "finish, %llu refused here\n", when, ufs_writes, ufs_write_bytes, ufs_write_errors,
		    ufs_write_refused);
	}
	if (ufs_nw != 0 || ufs_nwr != 0 || ufs_own_on) {
		printf("ufs: %s: core8: dry run %llu writes planned (%llu pieces, %llu not passing); shadow %llu ranges read back, %llu "
		    "different; native %llu writes (%llu bytes), %llu failed%s; own: %llu own reads failed, %llu asked of the loader "
		    "and refused\n", when, ufs_nw_planned, ufs_nw_pieces, ufs_nw_refused, ufs_shadow_checked, ufs_shadow_bad,
		    ufs_nw_native, ufs_nw_native_bytes, ufs_nw_bad, ufs_nwr_on ? " (native writes on)" : "", ufs_own_read_errors,
		    ufs_own_refused);
	}
}

static uint64_t
ufs_part_bytes(uint32_t part)
{
	return ufs_page->part[part].blocks * ufs_page->part[part].block_size;
}

/*
 * Bytes [offset, offset + len) of partition part into dst, whatever their alignment, through the
 * loader: the native blocks that cover them are read a buffer at a time and the wanted bytes
 * copied out.
 */
static int
ufs_read_mailbox(uint32_t part, uint64_t offset, uint8_t *dst, uint64_t len)
{
	uint64_t nbs = ufs_page->part[part].block_size, per = ufs_buffer_size / nbs;
	static uint8_t *bounce;
	int error = 0;

	if (bounce == NULL) {
		bounce = kalloc_data(ufs_buffer_size, Z_WAITOK);
		if (bounce == NULL) {
			return ENOMEM;
		}
	}
	lck_mtx_lock(&ufs_lock);
	if (ufshc_list_in()) {
		/* this kernel's own transfer list is in the controller: UEFI's driver must not be asked to ring */
		if (ufs_mailbox_refused++ < 4) {
			printf("ufs: %s: not asked of the loader while this kernel's own transfer list is in\n",
			    ufs_page->part[part].name);
		}
		lck_mtx_unlock(&ufs_lock);
		return EIO;
	}
	while (len > 0 && error == 0) {
		uint64_t first = offset / nbs, skip = offset % nbs;
		uint64_t count = (skip + len + nbs - 1) / nbs, take;

		if (count > per) {
			count = per;
		}
		take = count * nbs - skip;
		if (take > len) {
			take = len;
		}
		if (skip == 0 && take == count * nbs) {
			error = ufs_request(BLOCK_OP_READ, part, first, count, dst, NULL);   /* whole blocks: straight in */
		} else {
			error = ufs_request(BLOCK_OP_READ, part, first, count, bounce, NULL);
			if (error == 0) {
				memcpy(dst, bounce + skip, (size_t)take);
			}
		}
		offset += take;
		dst += take;
		len -= take;
	}
	lck_mtx_unlock(&ufs_lock);
	return error;
}

/*
 * (core8) Bytes [offset, offset + len) of the DSU image through its extents: the one an offset falls in found by halves,
 * then a piece of each extent the span crosses read from userdata's unit. The extents follow each other in the image
 * without a gap (ufs_dsu_find makes them so).
 */
static int
ufs_read_dsu_native(uint64_t offset, uint8_t *dst, uint64_t len)
{
	uint32_t lo = 0, hi = ufs_dsu_n;

	if (!ufs_dsu_native || ufs_dsu_n == 0 || offset > ufs_dsu_bytes || len > ufs_dsu_bytes - offset) {
		return EINVAL;
	}
	while (hi - lo > 1) {
		uint32_t mid = lo + (hi - lo) / 2;

		if (ufs_dsu_ext[mid].image_at <= offset) {
			lo = mid;
		} else {
			hi = mid;
		}
	}
	for (; len > 0; lo++) {
		const struct ufs_dsu_extent *e;
		uint64_t in, piece;
		int error;

		if (lo >= ufs_dsu_n) {
			return EIO;             /* (past the last extent: cannot be, the image's size bounds the span) */
		}
		e = &ufs_dsu_ext[lo];
		if (offset < e->image_at || offset - e->image_at >= e->len) {
			return EIO;             /* (a gap between extents: cannot be either) */
		}
		in = offset - e->image_at;
		piece = e->len - in < len ? e->len - in : len;
		error = ufshc_read(ufs_dsu_lun, e->unit_at + in, dst, piece);
		if (error != 0) {
			return error;
		}
		offset += piece;
		dst += piece;
		len -= piece;
	}
	return 0;
}

/* The same, through this kernel's own driver: the partition's unit, from where it begins there */
static int
ufs_read_native(uint32_t part, uint64_t offset, uint8_t *dst, uint64_t len)
{
	if (part >= ufs_parts || ufs_lun[part] == 0xff) {
		return ENXIO;
	}
	if (part == ufs_dsu_part && ufs_dsu_native) {
		return ufs_read_dsu_native(offset, dst, len);    /* (core8) the DSU image: through its extents */
	}
	return ufshc_read(ufs_lun[part], ufs_lun_offset[part] + offset, dst, len);
}

/* ---- (core8 stage 2) writes of this kernel's own: see ufs_nw above ---- */

/*
 * The pieces bytes [offset, offset + len) of the DSU image are on userdata's unit, cut by the extents: each to fn (LUN,
 * first block, blocks, the piece's place in the request). EINVAL if a piece is not whole 4096-byte blocks or the span is
 * not inside the image; else fn's first error, or 0.
 */
static int
ufs_dsu_pieces(uint64_t offset, uint64_t len, int (*fn)(void *arg, uint8_t lun, uint64_t lba, uint64_t blocks, uint64_t at),
    void *arg)
{
	uint32_t lo = 0, hi = ufs_dsu_n;
	uint64_t done = 0;

	if (!ufs_dsu_native || ufs_dsu_n == 0 || offset > ufs_dsu_bytes || len > ufs_dsu_bytes - offset) {
		return EINVAL;
	}
	while (hi - lo > 1) {
		uint32_t mid = lo + (hi - lo) / 2;

		if (ufs_dsu_ext[mid].image_at <= offset) {
			lo = mid;
		} else {
			hi = mid;
		}
	}
	for (; done < len; lo++) {
		const struct ufs_dsu_extent *e;
		uint64_t in, piece, unit_at;
		int error;

		if (lo >= ufs_dsu_n) {
			return EIO;
		}
		e = &ufs_dsu_ext[lo];
		if (offset + done < e->image_at || offset + done - e->image_at >= e->len) {
			return EIO;
		}
		in = offset + done - e->image_at;
		piece = e->len - in < len - done ? e->len - in : len - done;
		unit_at = e->unit_at + in;
		if (unit_at % 4096 != 0 || piece % 4096 != 0) {
			return EINVAL;
		}
		error = fn(arg, ufs_dsu_lun, unit_at / 4096, piece / 4096, done);
		if (error != 0) {
			return error;
		}
		done += piece;
	}
	return 0;
}

/* (dry run) a piece put through the whitelist against the windows a ufs_nwr=1 run would have; the first ones said */
struct ufs_nw_dry {
	uint64_t offset, len;
	uint32_t pieces, refused;
	uint8_t lun;
	uint64_t first, blocks;
};

static int
ufs_nw_dry_piece(void *arg, uint8_t lun, uint64_t lba, uint64_t blocks, __unused uint64_t at)
{
	struct ufs_nw_dry *d = arg;

	if (d->pieces++ == 0) {
		d->lun = lun;
		d->first = lba;
		d->blocks = blocks;
	}
	if (ufshc_write_check(ufs_plan, ufs_plan_n, lun, lba, blocks) != 0) {
		d->refused++;
	}
	return 0;
}

static void
ufs_nw_dry(uint64_t offset, uint64_t len)
{
	struct ufs_nw_dry d = { .offset = offset, .len = len };
	int error = ufs_dsu_pieces(offset, len, ufs_nw_dry_piece, &d);

	ufs_nw_planned++;
	ufs_nw_pieces += d.pieces;
	if (error != 0 || d.refused != 0) {
		ufs_nw_refused++;
	}
	if (ufs_nw_planned <= 16 || error != 0 || (d.refused != 0 && ufs_nw_refused <= 16)) {
		printf("ufs: nw dry run: darwin bytes %llu..%llu -> %u pieces, the first LUN %u blocks %llu..%llu: %s\n", offset,
		    offset + len - 1, d.pieces, d.lun, d.first, d.first + d.blocks - 1, error != 0 ? "NOT CUT INTO WHOLE BLOCKS" :
		    d.refused != 0 ? "REFUSED by the whitelist" : "would be written natively (WRITE(10) FUA, then SYNCHRONIZE CACHE)");
	}
}

/* (shadow) a write the loader made, kept to be read back natively once this kernel's list is in again */
static void
ufs_shadow_add(uint64_t offset, const uint8_t *src, uint64_t len)
{
	if (ufs_shadow == NULL) {
		ufs_shadow = kalloc_data(UFS_SHADOW_MAX * sizeof(*ufs_shadow), Z_WAITOK | Z_ZERO);
		if (ufs_shadow == NULL) {
			ufs_shadow_dropped++;
			return;
		}
	}
	for (uint32_t i = 0; i < ufs_shadow_n; i++) {
		if (!ufs_shadow[i].stale && ufs_shadow[i].offset < offset + len && offset < ufs_shadow[i].offset + ufs_shadow[i].len) {
			ufs_shadow[i].stale = true;     /* (written over since: what it had is not what is there) */
		}
	}
	if (ufs_shadow_n == UFS_SHADOW_MAX) {
		ufs_shadow_dropped++;
		return;
	}
	ufs_shadow[ufs_shadow_n].offset = offset;
	ufs_shadow[ufs_shadow_n].len = len;
	ufs_shadow[ufs_shadow_n].crc = crc32(0, src, (size_t)len);
	ufs_shadow[ufs_shadow_n].stale = false;
	ufs_shadow_n++;
}

/* (shadow) with this kernel's list in: every range kept read back natively, its CRC the one the loader was given */
static void
ufs_shadow_check(void)
{
	uint64_t chunk = 1u << 20, bad_before = ufs_shadow_bad, ranges = 0;
	uint8_t *b;

	if (ufs_shadow_n == 0) {
		return;
	}
	b = kalloc_data(chunk, Z_WAITOK);
	if (b == NULL) {
		return;
	}
	for (uint32_t i = 0; i < ufs_shadow_n; i++) {
		struct ufs_shadow *s = &ufs_shadow[i];
		uint32_t crc = 0;
		int error = 0;

		if (s->stale) {
			continue;
		}
		for (uint64_t at = 0; at < s->len && error == 0; at += chunk) {
			uint64_t n = s->len - at < chunk ? s->len - at : chunk;

			error = ufs_read_dsu_native(s->offset + at, b, n);
			if (error == 0) {
				crc = crc32(crc, b, (size_t)n);
			}
		}
		ranges++;
		ufs_shadow_checked++;
		ufs_shadow_bytes += s->len;
		if (error != 0 || crc != s->crc) {
			if (ufs_shadow_bad++ < 8) {
				ufs_say("ufs: nw shadow: darwin bytes %llu..%llu read back natively %s (CRC %08x, the loader was given %08x)\n",
				    s->offset, s->offset + s->len - 1, error != 0 ? "FAILED" : "DIFFERENT", crc, s->crc);
			}
		}
	}
	ufs_say("ufs: nw shadow: %llu ranges the loader wrote read back natively through the extents: %s (%llu ranges, %llu MB, "
	    "%llu different so far; %llu not kept: too many)\n", ranges, ufs_shadow_bad == bad_before ? "all the same" :
	    "SOME DIFFERENT", ufs_shadow_checked, ufs_shadow_bytes >> 20, ufs_shadow_bad, ufs_shadow_dropped);
	ufs_shadow_n = 0;
	kfree_data(b, chunk);
}

/* (real) a piece written: WRITE(10) FUA of its blocks, from its place in the request */
struct ufs_nw_real {
	const uint8_t *src;
	uint8_t lun;
};

static int
ufs_nw_real_piece(void *arg, uint8_t lun, uint64_t lba, uint64_t blocks, uint64_t at)
{
	struct ufs_nw_real *r = arg;

	r->lun = lun;
	return ufshc_write(lun, lba, r->src + at, blocks);
}

/*
 * Whole blocks [offset, offset + len) of darwin (the DSU image) from src, natively: the pieces written, the unit's cache
 * flushed, all of it read back natively and compared. 0, or an error (EIO for a read back that differs).
 */
static int
ufs_write_native(uint64_t offset, const uint8_t *src, uint64_t len)
{
	struct ufs_nw_real r = { .src = src, .lun = ufs_dsu_lun };
	uint64_t chunk = 1u << 20;
	uint8_t *b;
	int error;

	if (offset / 4096 < ufs_write_first) {
		return EROFS;                   /* (the system volume: never; ufs_write said so already, and the windows would) */
	}
	error = ufs_dsu_pieces(offset, len, ufs_nw_real_piece, &r);
	if (error == 0) {
		error = ufshc_sync(r.lun);
	}
	if (error != 0) {
		printf("ufs: nw: darwin bytes %llu..%llu: the native write FAILED (%d)\n", offset, offset + len - 1, error);
		return error;
	}
	b = kalloc_data(chunk, Z_WAITOK);
	if (b == NULL) {
		return ENOMEM;
	}
	for (uint64_t at = 0; at < len && error == 0; at += chunk) {
		uint64_t n = len - at < chunk ? len - at : chunk;

		error = ufs_read_dsu_native(offset + at, b, n);
		if (error == 0 && memcmp(b, src + at, (size_t)n) != 0) {
			printf("ufs: nw: darwin bytes %llu..%llu read back natively DIFFERENT\n", offset + at, offset + at + n - 1);
			error = EIO;
		}
	}
	kfree_data(b, chunk);
	if (error == 0) {
		ufs_nw_native++;
		ufs_nw_native_bytes += len;
	}
	return error;
}

/* The switches of lists, with the loader's mailbox held: nothing is asked of UEFI meanwhile */
static int
ufs_native_in(bool prove)
{
	int error;

	lck_mtx_lock(&ufs_lock);
	/* (a loader that did not answer may still be inside UEFI's driver) */
	error = ufs_dead ? EIO : ufshc_switch_in(prove);
	lck_mtx_unlock(&ufs_lock);
	return error;
}

static int
ufs_native_out(const char *why)
{
	int error;

	lck_mtx_lock(&ufs_lock);
	error = ufshc_switch_out(why);
	lck_mtx_unlock(&ufs_lock);
	return error;
}

/* The way chosen (ufs_native=, kern.hakios.ufs_native); if this kernel's own fails, the loader's */
static int
ufs_read(uint32_t part, uint64_t offset, uint8_t *dst, uint64_t len)
{
	int error;

	if (ufs_own_on) {
		/* (core8) the controller this kernel's for the run: no other way to go, and none is tried */
		error = ufs_lun[part] == 0xff ? ENXIO : ufs_read_native(part, offset, dst, len);
		if (error != 0 && ufs_own_read_errors++ < 8) {
			printf("ufs: %s: bytes %llu..%llu: this kernel's own read failed (%d), and there is no other way (ufs_own=1)\n",
			    ufs_page->part[part].name, offset, offset + len - 1, error);
		}
		return error;
	}
	if (ufs_native_on && ufs_lun[part] != 0xff) {
		error = ufs_read_native(part, offset, dst, len);
		if (error == 0) {
			return 0;
		}
		if (!ufs_write_busy) {
			/* (with the list out for a write of ours, not broken: this read just goes the other way) */
			if (ufs_native_on) {
				ufs_native_on = false;
				ufs_native_fallbacks++;
				printf("ufs: %s: bytes %llu..%llu: this kernel's own read failed (%d); through the loader from now on\n",
				    ufs_page->part[part].name, offset, offset + len - 1, error);
			}
			ufs_native_out("a read failed");
		}
	}
	error = ufs_read_mailbox(part, offset, dst, len);
	if (error != 0 && ufs_lun[part] != 0xff && ufshc_list_in()) {
		/*
		 * This kernel's own list went back in while the read waited for the loader's mailbox --
		 * the writing over (ufs_write_restore puts the list in with the mailbox held, and says
		 * reads may go through it only after), or kern.hakios.ufs_native=1 -- so the mailbox
		 * refused it, rightly, and the read goes through the list instead. Without this, every
		 * read that came in during the switch was an error for nothing (a page of the system
		 * volume, with DSU=2). A list that may be in but is not usable (lost, the path off)
		 * reads nothing here, and the error stands.
		 */
		error = ufs_read_native(part, offset, dst, len);
	}
	return error;
}

/*
 * Whole blocks [offset, offset + len) of the one partition that takes writes, from src, through
 * the loader. This kernel's own driver never writes -- its whitelist of commands has no write in
 * it -- so for the length of a write its transfer list goes out and UEFI's driver, which the
 * loader calls, has the controller again; reads meanwhile go through the loader too (ufs_read),
 * which is slower and right. Nothing of Darwin waits on this but the writer itself: the data volume
 * is in memory (ramfs) and only its copy for the next boot is written here.
 */
static int
ufs_write(uint32_t part, uint64_t offset, const uint8_t *src, uint64_t len)
{
	uint64_t nbs, per;
	int error = 0;

	if (!ufs_ready || ufs_write_part < 0 || part != (uint32_t)ufs_write_part) {
		ufs_write_refused++;
		return EROFS;
	}
	nbs = ufs_page->part[part].block_size;
	if (len == 0 || offset % nbs != 0 || len % nbs != 0) {
		return EINVAL;          /* whole blocks only: nothing is read before a write */
	}
	if (offset / nbs < ufs_write_first || offset > ufs_part_bytes(part) ||
	    len > ufs_part_bytes(part) - offset) {
		/* the Darwin volume, the cryptexes, and anything past the partition's end: never */
		ufs_write_refused++;
		return EROFS;
	}
	per = ufs_buffer_size / nbs;
	lck_mtx_lock(&ufs_write_mtx);
	/* (core8) ufs_nwr=1: natively, the list staying in; one that fails turns it off for the run */
	if (ufs_nwr_on) {
		error = ufs_write_native(offset, src, len);
		if (error == 0) {
			ufs_writes++;
			ufs_write_bytes += len;
			if (ufs_writes == 1 || ufs_writes % 1000 == 0) {
				ufs_say("ufs: nw: %llu native writes so far (%llu MB), each read back the same, %llu failed\n", ufs_writes,
				    ufs_write_bytes >> 20, ufs_nw_bad);
			}
			lck_mtx_unlock(&ufs_write_mtx);
			return 0;
		}
		ufs_nwr_on = false;
		ufs_nw_bad++;
		ufshc_writes_enable(false);
		ufs_say("ufs: nw: native writes OFF for the run after that (%d)%s\n", error, ufs_own_on ? "; ufs_own=1: no other way, "
		    "the write fails" : "; this one and the next through the loader");
		if (ufs_own_on) {
			ufs_write_errors++;
			lck_mtx_unlock(&ufs_write_mtx);
			return EIO;
		}
		error = 0;                      /* (through the loader, below, from the start of the request) */
	}
	if (ufs_own_on) {
		/* (core8) nobody to ask: without native writes a write is refused, as a read only medium would */
		if (ufs_own_refused++ < 4) {
			printf("ufs: darwin: a write refused: the controller is this kernel's for the run (ufs_own=1) and native writes "
			    "are off (ufs_nwr=1 turns them on)\n");
		}
		ufs_write_refused++;
		lck_mtx_unlock(&ufs_write_mtx);
		return EROFS;
	}
	/*
	 * The list goes out once, at the first write, and comes back when the device is closed: a
	 * whole data volume is written a bufferful at a time, and switching the controller's list
	 * for each of those would say so a hundred times over and buy nothing. ufs_native_on is
	 * cleared first, so that a reader about to start goes the other way of its own accord; one
	 * already inside this kernel's driver gets an error and is sent the other way by
	 * ufs_write_busy.
	 */
	if (!ufs_write_out) {
		ufs_write_was_native = ufs_native_on;
		ufs_write_busy = true;
		ufs_write_out = true;
		if (ufs_write_was_native) {
			ufs_native_on = false;
			ufs_native_out("writing the data volume into darwin");
		}
	}
	while (len > 0 && error == 0) {
		uint64_t count = len / nbs;

		if (count > per) {
			count = per;
		}
		lck_mtx_lock(&ufs_lock);
		if (ufshc_list_in()) {
			/* it did not go out after all: UEFI's driver must not be asked to ring */
			error = EIO;
		} else {
			error = ufs_request(BLOCK_OP_WRITE, part, offset / nbs, count, NULL, src);
		}
		lck_mtx_unlock(&ufs_lock);
		if (error == 0 && ufs_nw == 1) {
			ufs_nw_dry(offset, count * nbs);         /* (core8) what a native write would have been */
		} else if (error == 0 && ufs_nw == 2) {
			ufs_shadow_add(offset, src, count * nbs);   /* (core8) to be read back natively */
		}
		offset += count * nbs;
		src += count * nbs;
		len -= count * nbs;
	}
	if (ufs_restore_call != NULL && ufs_write_was_native) {
		/* (core8) the list back in once the writing has been quiet for 2 s (ramfs on flash never closes the device) */
		uint64_t deadline;

		clock_interval_to_deadline(2, NSEC_PER_SEC, &deadline);
		thread_call_enter_delayed(ufs_restore_call, deadline);
	}
	lck_mtx_unlock(&ufs_write_mtx);
	if (error != 0) {
		ufs_write_errors++;
	}
	return error;
}

/* The writing over: this kernel's own transfer list back in, and reads through it again. */
static void
ufs_write_restore(void)
{
	lck_mtx_lock(&ufs_write_mtx);
	if (ufs_write_out) {
		if (ufs_write_was_native && ufs_native_in(true) == 0) {
			ufs_native_on = true;
			if (ufs_nw == 2) {
				ufs_shadow_check();     /* (core8) what the loader wrote, read back natively */
			}
		}
		ufs_write_busy = false;
		ufs_write_out = false;
	}
	lck_mtx_unlock(&ufs_write_mtx);
}

/* (core8) the thread call: 2 s without a write */
static void
ufs_restore_fire(__unused thread_call_param_t p0, __unused thread_call_param_t p1)
{
	ufs_write_restore();
}

/*
 * (popsicle) the writable part of darwin, for ramfs on flash (fs/ramfs/ramfs_flash.h): bytes from the first block a
 * write may reach to the partition's end. Offsets are into darwin; whole 4096-byte blocks.
 */
uint64_t hakios_ufs_store_first(void);
uint64_t hakios_ufs_store_bytes(void);
int hakios_ufs_store_rw(uint64_t offset, void *data, size_t len, bool write);

uint64_t
hakios_ufs_store_first(void)
{
	return ufs_ready && ufs_write_part >= 0 ? ufs_write_first * 4096 : 0;
}

uint64_t
hakios_ufs_store_bytes(void)
{
	return ufs_ready && ufs_write_part >= 0 ? ufs_part_bytes((uint32_t)ufs_write_part) : 0;
}

int
hakios_ufs_store_rw(uint64_t offset, void *data, size_t len, bool write)
{
	if (!ufs_ready || ufs_write_part < 0) {
		return ENXIO;
	}
	if (offset < ufs_write_first * 4096) {
		return EROFS;
	}
	return write ? ufs_write((uint32_t)ufs_write_part, offset, data, len) :
	       ufs_read((uint32_t)ufs_write_part, offset, data, len);
}

/* ---- the devices ---- */

static int
ufs_open(dev_t dev, int flags, __unused int devtype, __unused proc_t p)
{
	if (!ufs_ready || (uint32_t)minor(dev) >= ufs_parts || (ufs_page->part[minor(dev)].flags & BLOCK_PART_UNIT)) {
		return ENXIO;
	}
	if (flags & FWRITE) {
		return EROFS;           /* a block device of this driver never writes */
	}
	return 0;
}

/* The same, for the character devices: the one partition that takes writes may be opened for them. */
static int
ufs_copen(dev_t dev, int flags, int devtype, proc_t p)
{
	if ((flags & FWRITE) && ufs_write_part >= 0 && (uint32_t)minor(dev) == (uint32_t)ufs_write_part) {
		flags &= ~FWRITE;
	}
	return ufs_open(dev, flags, devtype, p);
}

static int
ufs_close(__unused dev_t dev, __unused int flags, __unused int devtype, __unused proc_t p)
{
	return 0;
}

static void ufs_write_restore(void);

/* The last close of /dev/rufs_darwin ends the writing: this kernel's own transfer list goes back in. */
static int
ufs_cclose(dev_t dev, int flags, int devtype, proc_t p)
{
	if (ufs_write_part >= 0 && (uint32_t)minor(dev) == (uint32_t)ufs_write_part) {
		ufs_write_restore();
	}
	return ufs_close(dev, flags, devtype, p);
}

/* One request of the block device's, served in this thread: read, its residue and error set, done. */
static void
ufs_serve(buf_t bp)
{
	uint32_t part = (uint32_t)minor(buf_device(bp));
	uint64_t offset, len, size;
	int error;

	if (!ufs_ready || part >= ufs_parts) {
		buf_seterror(bp, ENXIO);
		buf_biodone(bp);
		return;
	}
	if (!(buf_flags(bp) & B_READ)) {
		buf_seterror(bp, EROFS);         /* this device never writes */
		buf_biodone(bp);
		return;
	}
	size = ufs_part_bytes(part);
	offset = (uint64_t)buf_blkno(bp) * ufs_bsize[part];
	len = buf_count(bp);
	if (offset >= size) {
		buf_seterror(bp, offset == size ? 0 : EINVAL);
		buf_setresid(bp, buf_count(bp));
		buf_biodone(bp);
		return;
	}
	if (offset + len > size) {
		len = size - offset;
	}
	error = ufs_read(part, offset, (uint8_t *)buf_dataptr(bp), len);
	buf_setresid(bp, (uint32_t)(buf_count(bp) - (error ? 0 : len)));
	if (error) {
		buf_seterror(bp, error);
	}
	buf_biodone(bp);
}

/*
 * Requests that do not wait (B_ASYNC: the file system's read-ahead, the cluster layer's) are served
 * by a few threads of this driver's own, so that the thread that asked goes on, and one thread's
 * read-ahead has several reads in flight at once -- what the slots of this kernel's own UFS driver
 * are for. ufs_workers=N: the requests that do not wait (read-ahead) served by N threads of this
 * driver's own, up to 16 (default 4); 0: each in the thread that asks, as before. A request that
 * waits is served in its own thread all the same.
 */
#define UFS_QUEUE           128
static buf_t ufs_queue[UFS_QUEUE];
static uint32_t ufs_queue_head, ufs_queue_tail;  /* (ufs_queue_lock) */
static uint32_t ufs_workers = 4;
static bool ufs_workers_on;
static LCK_MTX_DECLARE(ufs_queue_lock, &ufs_lck_grp);

static void
ufs_worker(__unused void *arg, __unused wait_result_t wr)
{
	for (;;) {
		buf_t bp;

		lck_mtx_lock(&ufs_queue_lock);
		while (ufs_queue_head == ufs_queue_tail) {
			msleep(&ufs_queue_head, &ufs_queue_lock, PRIBIO, "ufsq", NULL);
		}
		bp = ufs_queue[ufs_queue_head++ % UFS_QUEUE];
		lck_mtx_unlock(&ufs_queue_lock);
		ufs_serve(bp);
	}
}

static void
ufs_strategy(buf_t bp)
{
	if ((buf_flags(bp) & B_ASYNC) && ufs_workers_on) {
		bool queued = false;

		lck_mtx_lock(&ufs_queue_lock);
		if (ufs_queue_tail - ufs_queue_head < UFS_QUEUE) {
			ufs_queue[ufs_queue_tail++ % UFS_QUEUE] = bp;
			ufs_async++;
			if (ufs_queue_tail - ufs_queue_head > ufs_queue_most) {
				ufs_queue_most = ufs_queue_tail - ufs_queue_head;
			}
			queued = true;
			wakeup_one((caddr_t)&ufs_queue_head);
		} else {
			ufs_async_inline++;     /* (the queue full: this one served here) */
		}
		lck_mtx_unlock(&ufs_queue_lock);
		if (queued) {
			return;
		}
	}
	ufs_serve(bp);
}

/* the threads that serve requests that do not wait (ufs_workers) */
static void
ufs_workers_start(void)
{
	unsigned started = 0;

	PE_parse_boot_argn("ufs_workers", &ufs_workers, sizeof(ufs_workers));
	for (uint32_t i = 0; i < ufs_workers && i < 16; i++) {
		thread_t thread;

		if (kernel_thread_start(ufs_worker, NULL, &thread) == KERN_SUCCESS) {
			thread_deallocate(thread);
			started++;
		}
	}
	ufs_workers_on = started != 0;
	if (started != 0) {
		printf("ufs: %u threads serve the requests that do not wait (ufs_workers=0: each in the thread that asks)\n", started);
	}
}

static int
ufs_ioctl(dev_t dev, u_long cmd, caddr_t data, __unused int fflag, __unused proc_t p)
{
	uint32_t part = (uint32_t)minor(dev), native;

	if (!ufs_ready || part >= ufs_parts) {
		return ENXIO;
	}
	native = ufs_page->part[part].block_size;
	switch (cmd) {
	case DKIOCGETBLOCKSIZE:
		*(uint32_t *)data = ufs_bsize[part];
		return 0;
	case DKIOCSETBLOCKSIZE:
		/*
		 * spec_open() sets the block size to 512 to count the device in 512-byte blocks and
		 * then back, and treats a refusal as a broken device; reads are by byte here, so any
		 * power of two from 512 to the native block size will do.
		 */
		if (*(uint32_t *)data < 512 || *(uint32_t *)data > native ||
		    (*(uint32_t *)data & (*(uint32_t *)data - 1)) != 0) {
			return EINVAL;
		}
		ufs_bsize[part] = *(uint32_t *)data;
		return 0;
	case DKIOCGETPHYSICALBLOCKSIZE:
		*(uint32_t *)data = native;
		return 0;
	case DKIOCGETBLOCKCOUNT:
		*(uint64_t *)data = ufs_part_bytes(part) / ufs_bsize[part];
		return 0;
	case DKIOCISWRITABLE:
		*(uint32_t *)data = 0;  /* the block device, which is what a filesystem would ask */
		return 0;
	case DKIOCGETMAXBLOCKCOUNTREAD:
		*(uint64_t *)data = ufs_buffer_size / ufs_bsize[part];
		return 0;
	default:
		return ENOTTY;
	}
}

static int
ufs_psize(dev_t dev)
{
	uint32_t part = (uint32_t)minor(dev);

	return ufs_ready && part < ufs_parts ? (int)ufs_bsize[part] : -1;
}

/*
 * A read of /dev/rufs_NAME: a bufferful at a time into memory of this kernel's and out to the
 * reader with uiomove. Not physio, which hands the driver the reader's own address to copy to --
 * and this kernel may not touch user memory itself (PAN): the copy has to go through uiomove.
 * Nothing of this driver is held while it does, for a fault in the reader's memory can come back
 * here as a read of the storage.
 */
static int
ufs_cread(dev_t dev, struct uio *uio, __unused int ioflag)
{
	uint32_t part = (uint32_t)minor(dev);
	uint64_t size;
	uint8_t *bounce;
	int error = 0;

	if (!ufs_ready || part >= ufs_parts) {
		return ENXIO;
	}
	size = ufs_part_bytes(part);
	if (uio_offset(uio) < 0) {
		return EINVAL;
	}
	bounce = kalloc_data(ufs_buffer_size, Z_WAITOK);
	if (bounce == NULL) {
		return ENOMEM;
	}
	while (error == 0 && uio_resid(uio) > 0 && (uint64_t)uio_offset(uio) < size) {
		uint64_t at = (uint64_t)uio_offset(uio), want = (uint64_t)uio_resid(uio);

		if (want > ufs_buffer_size) {
			want = ufs_buffer_size;
		}
		if (want > size - at) {
			want = size - at;
		}
		error = ufs_read(part, at, bounce, want);
		if (error == 0) {
			error = uiomove((caddr_t)bounce, (int)want, uio);
		}
	}
	kfree_data(bounce, ufs_buffer_size);
	return error;
}

/*
 * A write to /dev/rufs_darwin: whole blocks, out of user memory a bufferful at a time and into the
 * partition. Nothing of this driver is held while user memory is touched -- a fault there can come
 * back as a read of the storage -- so the bytes are taken first and written after.
 */
static int
ufs_cwrite(dev_t dev, struct uio *uio, __unused int ioflag)
{
	uint32_t part = (uint32_t)minor(dev);
	uint64_t nbs;
	uint8_t *bounce;
	int error = 0;

	if (!ufs_ready || part >= ufs_parts || ufs_write_part < 0 || part != (uint32_t)ufs_write_part) {
		return EROFS;
	}
	if (ufs_var_busy_pid != proc_selfpid()) {
		/* one writer of the store at a time, and it says so first (kern.hakios.var_busy) */
		ufs_write_refused++;
		return EPERM;
	}
	nbs = ufs_page->part[part].block_size;
	if (uio_offset(uio) < 0 || (uint64_t)uio_offset(uio) % nbs != 0 || (uint64_t)uio_resid(uio) % nbs != 0) {
		return EINVAL;
	}
	bounce = kalloc_data(ufs_buffer_size, Z_WAITOK);
	if (bounce == NULL) {
		return ENOMEM;
	}
	while (error == 0 && uio_resid(uio) > 0) {
		user_ssize_t want = uio_resid(uio);
		off_t at = uio_offset(uio);

		if (want > (user_ssize_t)ufs_buffer_size) {
			want = (user_ssize_t)ufs_buffer_size;
		}
		error = uiomove((caddr_t)bounce, (int)want, uio);
		if (error == 0) {
			error = ufs_write(part, (uint64_t)at, bounce, (uint64_t)want);
			if (error != 0) {
				/* these bytes did not go in: the write is to say so, not to count them */
				uio_setoffset(uio, at);
				uio_setresid(uio, uio_resid(uio) + want);
			}
		}
	}
	kfree_data(bounce, ufs_buffer_size);
	return error;
}

static const struct bdevsw ufs_bdevsw = {
	.d_open     = ufs_open,
	.d_close    = ufs_close,
	.d_strategy = ufs_strategy,
	.d_ioctl    = ufs_ioctl,
	.d_dump     = eno_dump,
	.d_psize    = ufs_psize,
	.d_type     = D_DISK,
};

static const struct cdevsw ufs_cdevsw = {
	.d_open       = ufs_copen,
	.d_close      = ufs_cclose,
	.d_read       = ufs_cread,
	.d_write      = ufs_cwrite,
	.d_ioctl      = ufs_ioctl,
	.d_stop       = eno_stop,
	.d_reset      = eno_reset,
	.d_ttys       = NULL,
	.d_select     = eno_select,
	.d_mmap       = eno_mmap,
	.d_strategy   = eno_strat,
	.d_reserved_1 = eno_getc,
	.d_reserved_2 = eno_putc,
	.d_type       = D_DISK,
};

/*
 * The orderly end of a run, from osfmk/arm64/loader_return.c, in the thread that is about to hand
 * control back: ask the saver for the data volume and wait for it, so that a run need not have
 * been told to save. Bounded, and only when a saver registered -- the loader goes on feeding the
 * watchdog for a minute past the run's own budget, and the host waits a hundred seconds past it,
 * so twenty seconds here is well inside both. Nothing else of the way out has happened yet: the
 * GPU, the DSPs and this kernel's transfer list are still as the run had them.
 */
void hakios_ramfs_flash_commit(const char *why);       /* (popsicle) fs/ramfs/ramfs_flash.h */
static void ufs_var_save_wait(void);
static void ufs_klog_final(void);

void
hakios_var_save_on_return(void)
{
	hakios_ramfs_flash_commit("the run is ending");    /* (popsicle) /private/var on flash: down before the loader */
	ufs_var_save_wait();
	if (ufs_klog != 0) {
		/* (core8) this kernel's list back in if a write had it out (the shadow's read back with it), the log's last round */
		ufs_write_restore();
		ufs_klog_final();
	}
}

static void
ufs_var_save_wait(void)
{
	uint32_t ms = VAR_SAVE_MS;
	uint64_t waited = 0;

	if (!ufs_ready || ufs_write_part < 0 || ufs_var_save != VAR_SAVE_IDLE) {
		return;
	}
	PE_parse_boot_argn("var_save_ms", &ms, sizeof(ms));
	printf("var_store: the run is ending: the data volume is asked for\n");
	ufs_var_save = VAR_SAVE_WANTED;
	while (ufs_var_save != VAR_SAVE_DONE && waited < ms) {
		IOSleep(20);
		waited += 20;
	}
	if (ufs_var_save == VAR_SAVE_DONE) {
		/* what it made of it is in its own lines: this only says it answered */
		printf("var_store: the saver has finished after %llu ms\n", waited);
	} else {
		printf("var_store: the saver did not answer in %u ms: the store keeps what it had\n", ms);
	}
}

/* ---- the check: the partitions there are images of, hashed as the loader hashes them ---- */

static const struct {
	const char *name;
	uint64_t bytes;
} ufs_references[] = {
	{ "bluetooth", 503808 }, { "abl", 208896 }, { "aop", 208896 }, { "xbl", 3706880 },
	{ "tz", 3710976 }, { "hyp", 3653632 }, { "dsp", 67108864 }, { "modem", 214265856 },
};

static bool
ufs_is_reference(const char *name, const char *ref)
{
	size_t n = strlen(ref);

	return strncmp(name, ref, n) == 0 &&
	       (name[n] == 0 || (name[n] == '_' && (name[n + 1] == 'a' || name[n + 1] == 'b') && name[n + 2] == 0));
}

static void
ufs_check(void *arg, __unused wait_result_t wr)
{
	uint8_t *chunk = kalloc_data(1 << 20, Z_WAITOK);

	/*
	 * Not at once: what the kernel prints in its first minute or so does not come back with the
	 * log on the phone (the first line that does is from long after this driver has started), so
	 * the check waits until it will be read -- unless it runs right at the start (ufs_check=2, then
	 * back to the loader: the log is short).
	 */
	if (arg == NULL) {
		IOSleep(40000);
	}
	printf("ufs: check: %u partitions of the phone's storage, read through %s\n", ufs_parts,
	    ufs_native_on ? "this kernel's own UFS driver" : "the loader's page");
	for (uint32_t part = 0; chunk != NULL && part < ufs_parts; part++) {
		for (unsigned r = 0; r < sizeof(ufs_references) / sizeof(ufs_references[0]); r++) {
			uint64_t h = 0xcbf29ce484222325ULL, done = 0, started = mach_absolute_time(), ns;
			uint64_t bytes = ufs_references[r].bytes;
			int error = 0;

			if (!ufs_is_reference((const char *)ufs_page->part[part].name, ufs_references[r].name)) {
				continue;
			}
			while (done < bytes && error == 0) {
				uint64_t n = bytes - done < (1 << 20) ? bytes - done : (1 << 20);

				error = ufs_read(part, done, chunk, n);
				for (uint64_t i = 0; error == 0 && i < n; i++) {
					h = (h ^ chunk[i]) * 0x100000001b3ULL;
				}
				done += n;
			}
			absolutetime_to_nanoseconds(mach_absolute_time() - started, &ns);
			if (error) {
				printf("ufs: check %s: read failed (%d)\n", ufs_page->part[part].name, error);
			} else {
				printf("ufs: check %s: fnv %llx over %llu bytes, %llu ms\n", ufs_page->part[part].name,
				    h, bytes, ns / 1000000);
			}
		}
	}
	if (chunk != NULL) {
		kfree_data(chunk, 1 << 20);
	}
	printf("ufs: check done: %llu requests, %llu errors, %llu bytes, %llu ms waiting\n",
	    ufs_requests, ufs_errors, ufs_bytes, ufs_wait_us / 1000);
}

/*
 * ufs_bench=1: what one request through the loader costs, by size. The partition "darwin" is
 * read from the front, a different stretch for every size so that nothing the storage itself may
 * have kept is read twice; for each size, MB/s and microseconds a request, split into the time
 * core 0 spent in ReadBlocks (its clock in the page, read before and after), the rest of waiting
 * for its answer (noticing the request, answering), and copying out of its buffer.
 */
static void
ufs_bench(__unused void *arg, __unused wait_result_t wr)
{
	static const uint32_t sizes[] = { 4096, 16384, 65536, 262144, 1048576, 4194304 };
	uint8_t *dst = kalloc_data(ufs_buffer_size, Z_WAITOK);
	uint32_t part = BLOCK_MAX_PARTS;
	uint64_t base = 0;

	for (uint32_t i = 0; i < ufs_parts; i++) {
		if (strcmp((const char *)ufs_page->part[i].name, "darwin") == 0) {
			part = i;
		}
	}
	if (dst == NULL || part == BLOCK_MAX_PARTS) {
		printf("ufs: bench: no partition darwin, or no memory\n");
		return;
	}
	for (unsigned z = 0; z < sizeof(sizes) / sizeof(sizes[0]); z++) {
		uint64_t total = sizes[z] <= 16384 ? (16ULL << 20) : (128ULL << 20), done = 0, n = 0;
		uint64_t wait0 = ufs_wait_us, copy0 = ufs_copy_us, loader0 = ufs_page->answer.ticks;
		uint64_t started = mach_absolute_time(), ns, loader_ns;
		int error = 0;

		while (done < total && error == 0) {
			error = ufs_read(part, base + done, dst, sizes[z]);
			done += sizes[z];
			n++;
		}
		absolutetime_to_nanoseconds(mach_absolute_time() - started, &ns);
		absolutetime_to_nanoseconds(ufs_page->answer.ticks - loader0, &loader_ns);
		printf("ufs: bench: %7u bytes a request: %4llu MB/s, %llu requests, %llu us each: "
		    "ReadBlocks %llu, the rest of waiting %llu, copying %llu%s\n", sizes[z],
		    ns ? (done * 1000ULL) / ns : 0, n, ns / 1000 / n, loader_ns / 1000 / n,
		    (ufs_wait_us - wait0 - loader_ns / 1000) / n, (ufs_copy_us - copy0) / n,
		    error ? " (an error)" : "");
		base += total;
	}
	kfree_data(dst, ufs_buffer_size);
	hakios_ufs_report("after the bench");
}

/* ---- this kernel's own driver: which unit is which, and whether it reads what the loader reads ---- */

static uint64_t
ufs_fnv(uint64_t h, const uint8_t *p, uint64_t n)
{
	for (uint64_t i = 0; i < n; i++) {
		h = (h ^ p[i]) * 0x100000001b3ULL;
	}
	return h;
}

static uint32_t
ufs_entry(const char *name)
{
	for (uint32_t i = 0; i < ufs_parts; i++) {
		if (strcmp((const char *)ufs_page->part[i].name, name) == 0) {
			return i;
		}
	}
	return BLOCK_MAX_PARTS;
}

/*
 * For the kernel's own drivers (the modem's file systems, hakios_mpss.c): bytes [offset, offset + len)
 * of the partition of that name (or of its _a or _b slot), and how big it is. ENXIO without the
 * storage, ENOENT without the partition; nothing is written.
 */
int
hakios_ufs_read_partition(const char *name, uint64_t offset, uint8_t *dst, uint64_t len, uint64_t *bytes)
{
	uint32_t part;

	if (ufs_page == NULL) {
		return ENXIO;
	}
	part = ufs_entry(name);
	for (const char *slot = "_a"; part == BLOCK_MAX_PARTS && slot[0] != 0; slot = slot[1] == 'a' ? "_b" : "") {
		char slotted[48];

		snprintf(slotted, sizeof(slotted), "%s%s", name, slot);
		part = ufs_entry(slotted);
	}
	if (part == BLOCK_MAX_PARTS) {
		return ENOENT;
	}
	if (bytes != NULL) {
		*bytes = ufs_part_bytes(part);
	}
	if (len == 0) {
		return 0;
	}
	/* (written without a sum: offset + len wraps for an offset near 2^64) */
	if (offset > ufs_part_bytes(part) || len > ufs_part_bytes(part) - offset) {
		return EINVAL;
	}
	return ufs_read(part, offset, dst, len);
}

/*
 * Which logical unit each unit the loader lists is (their device paths do not say): unit k is
 * taken to be LUN k (ordinary logical units only: never a well-known one), and it is so only if
 * block 1 (the GPT header, with the unit's own GUID in it) read through the loader
 * is the same as block 1 of that LUN read here; no other LUN is read. The loader's reads are made
 * first, with UEFI's list in; then this kernel's list goes in (with its proof) and stays in.
 */
static bool
ufs_native_map(bool all_units)
{
	uint8_t *mine = kalloc_data(4096, Z_WAITOK), *theirs = kalloc_data(BLOCK_MAX_UNITS * 4096, Z_WAITOK);
	uint32_t units[BLOCK_MAX_UNITS], n = 0, mask = 0, darwin = ufs_entry("darwin");
	bool good = mine != NULL && theirs != NULL;

	memset(ufs_lun, 0xff, sizeof(ufs_lun));
	for (uint32_t i = 0; good && i < ufs_parts && n < BLOCK_MAX_UNITS; i++) {
		volatile struct loader_block_part *e = &ufs_page->part[i];

		if ((e->flags & BLOCK_PART_UNIT) == 0 || e->unit >= 8) {
			continue;
		}
		if (!all_units && (darwin == BLOCK_MAX_PARTS || ufs_page->part[darwin].unit != e->unit)) {
			continue;
		}
		if (e->block_size != 4096 || ufs_read_mailbox(i, 4096, theirs + n * 4096, 4096) != 0 ||
		    memcmp(theirs + n * 4096, "EFI PART", 8) != 0) {
			printf("ufs: native: %s: no GPT header to know it by (block size %u)\n", e->name, e->block_size);
			good = false;
			break;
		}
		units[n++] = i;
		mask |= 1u << e->unit;
		ufs_native_luns = n;
	}
	if (good && !all_units && (n != 1 || ufs_page->part[units[0]].unit != 0)) {
		printf("ufs: native: darwin is not on the first unit the loader lists: not LUN 0, not read here\n");
		good = false;
	}
	ufshc_set_luns(mask);
	if (good && ufs_native_in(true) != 0) {
		good = false;
	}
	for (uint32_t k = 0; good && k < n; k++) {
		volatile struct loader_block_part *e = &ufs_page->part[units[k]];

		if (ufshc_read((uint8_t)e->unit, 4096, mine, 4096) != 0 || memcmp(mine, theirs + k * 4096, 4096) != 0) {
			printf("ufs: native: %s: LUN %u's block 1 is NOT what the loader reads as its block 1\n", e->name, e->unit);
			good = false;
		} else {
			printf("ufs: native: %s is LUN %u: its GPT header read both ways is the same\n", e->name, e->unit);
		}
	}
	if (!good) {
		ufs_native_out("the units could not be told");
		memset(ufs_lun, 0xff, sizeof(ufs_lun));
	} else {
		for (uint32_t i = 0; i < ufs_parts; i++) {
			volatile struct loader_block_part *e = &ufs_page->part[i];

			if (e->unit < 8 && (mask & (1u << e->unit)) && e->block_size == 4096) {
				ufs_lun[i] = (uint8_t)e->unit;
				ufs_lun_offset[i] = e->start_lba * 4096;
			}
		}
	}
	if (mine != NULL) {
		kfree_data(mine, 4096);
	}
	if (theirs != NULL) {
		kfree_data(theirs, BLOCK_MAX_UNITS * 4096);
	}
	return good;
}

/* ---- (core8) the DSU image's extents, as Android's lp_metadata has them (see ufs_hci4 above) ---- */

static uint32_t
ufs_le32(const uint8_t *p)
{
	uint32_t v;

	memcpy(&v, p, sizeof(v));               /* (an extent is 24 bytes packed: its 64-bit fields lie on 4 bytes only) */
	return v;
}

static uint64_t
ufs_le64(const uint8_t *p)
{
	uint64_t v;

	memcpy(&v, p, sizeof(v));
	return v;
}

/*
 * system_gsi's extents from one lp_metadata whose geometry block is at p, room bytes from there on: how many (into out),
 * or 0 -- not one, or not one to take (why says so). The loader's dsu_parse() reads the same fields; this is stricter
 * only in that an extent must be on block device 0 (userdata, the one device a DSU image's metadata names).
 */
static uint32_t
ufs_lp_parse(const uint8_t *p, uint64_t room, uint64_t userdata_sectors, struct ufs_lp_extent *out, const char **why)
{
	const uint8_t *h = p + 4096, *t;
	uint32_t header_size, tables_size, po, pn, ps, eo, en, es;

	if (room < 4096 + 256 || ufs_le32(h) != UFS_LP_HEADER) {
		return 0;
	}
	header_size = ufs_le32(h + 8);
	tables_size = ufs_le32(h + 44);
	if (header_size < 128 || header_size > 256 || tables_size > room - 4096 - header_size) {
		*why = "its tables are longer than the window read";
		return 0;
	}
	t = h + header_size;
	po = ufs_le32(h + 80), pn = ufs_le32(h + 84), ps = ufs_le32(h + 88);
	eo = ufs_le32(h + 92), en = ufs_le32(h + 96), es = ufs_le32(h + 100);
	if (ps < 52 || es < 24 || (uint64_t)po + (uint64_t)pn * ps > tables_size || (uint64_t)eo + (uint64_t)en * es > tables_size) {
		*why = "its tables do not fit in it";
		return 0;
	}
	for (uint32_t i = 0; i < pn; i++) {
		const uint8_t *e = t + po + (uint64_t)i * ps;
		uint32_t first, n;

		if (memcmp(e, "system_gsi", sizeof("system_gsi")) != 0) {
			continue;
		}
		first = ufs_le32(e + 40);
		n = ufs_le32(e + 44);
		if (n == 0 || n > UFS_DSU_MAX_EXTENTS || (uint64_t)first + n > en) {
			*why = n > UFS_DSU_MAX_EXTENTS ? "system_gsi has more extents than are taken" : "system_gsi's extent list is not right";
			return 0;
		}
		for (uint32_t x = 0; x < n; x++) {
			const uint8_t *ex = t + eo + (uint64_t)(first + x) * es;
			uint64_t count = ufs_le64(ex), sector = ufs_le64(ex + 12);

			/* (not "sector + count > userdata_sectors": a start or a length near 2^64 makes that sum small) */
			if (ufs_le32(ex + 8) != 0 /* linear */ || ufs_le32(ex + 20) != 0 /* block device 0 */ ||
			    count > userdata_sectors || sector > userdata_sectors - count) {
				*why = "an extent is not linear, not on userdata, or not inside it";
				return 0;
			}
			out[x].sector = sector;
			out[x].count = count;
		}
		return n;
	}
	return 0;
}

/* (core8) extents by where they are on the unit, to see that no two overlap */
static int
ufs_extent_order(const void *a, const void *b)
{
	const struct ufs_dsu_extent *x = a, *y = b;

	return x->unit_at < y->unit_at ? -1 : x->unit_at > y->unit_at ? 1 : 0;
}

/*
 * The DSU image's extents, read with rd -- through the loader (its list in: this runs before this kernel's goes in), or
 * (ufs_own=1) this kernel's own reads -- into ufs_dsu_ext. true if there is no DSU image, or there is and its extents are
 * known; false: it is not to be read here.
 */
static bool
ufs_dsu_find(int (*rd)(uint32_t part, uint64_t offset, uint8_t *dst, uint64_t len))
{
	uint32_t meta = ufs_entry("metadata"), data = ufs_entry("userdata"), first_n = 0;
	uint64_t window = ufs_buffer_size, step = window / 4, meta_bytes, data_sectors, found = 0, seen = 0, total = 0, base;
	struct ufs_lp_extent *got = NULL, *first = NULL;
	struct ufs_dsu_extent *ext = NULL;
	const char *why = NULL;
	uint32_t m = 0, unaligned = 0;
	uint8_t *w = NULL;
	bool good = false;

	ufs_dsu_part = BLOCK_MAX_PARTS;
	for (uint32_t i = 0; i < ufs_parts; i++) {
		if (ufs_page->part[i].flags & BLOCK_PART_DSU) {
			ufs_dsu_part = i;
		}
	}
	if (ufs_dsu_part == BLOCK_MAX_PARTS) {
		return true;            /* no DSU image: nothing of this to do */
	}
	if (meta == BLOCK_MAX_PARTS || data == BLOCK_MAX_PARTS) {
		printf("ufs: dsu: no %s partition: the image's extents are not known here\n", meta == BLOCK_MAX_PARTS ? "metadata" : "userdata");
		return false;
	}
	if (ufs_page->part[data].block_size != 4096 || ufs_page->part[ufs_dsu_part].block_size != 4096 ||
	    (ufs_page->part[data].flags & (BLOCK_PART_UNIT | BLOCK_PART_DSU)) != 0 || ufs_page->part[data].unit >= 8 ||
	    ufs_page->part[data].start_lba > UINT64_MAX / 4096 / 2) {
		printf("ufs: dsu: userdata is not a partition of 4096-byte blocks on a known unit\n");
		return false;
	}
	meta_bytes = ufs_part_bytes(meta);
	data_sectors = ufs_part_bytes(data) / 512;
	w = kalloc_data(window, Z_WAITOK);
	got = kalloc_data(UFS_DSU_MAX_EXTENTS * sizeof(*got), Z_WAITOK);
	first = kalloc_data(UFS_DSU_MAX_EXTENTS * sizeof(*first), Z_WAITOK);
	if (w == NULL || got == NULL || first == NULL) {
		why = "no memory";
		goto out;
	}
	/* windows of the buffer's size, a quarter apart: a copy starting in a window's first quarter is whole in it (dsu_place.c) */
	for (uint64_t at = 0, last = 0; !last && at < meta_bytes; at += step) {
		uint64_t n = meta_bytes - at < window ? meta_bytes - at : window;

		n -= n % 4096;
		if (n == 0) {
			break;
		}
		last = at + n == meta_bytes;
		if (rd(meta, at, w, n) != 0) {
			why = "a read of the metadata partition failed";
			found = 0;
			goto out;
		}
		for (uint64_t b = 0; b + 4096 <= n && (b < step || last); b += 4096) {
			uint32_t k;

			if (ufs_le32(w + b) != UFS_LP_GEOMETRY) {
				continue;
			}
			seen++;
			k = ufs_lp_parse(w + b, n - b, data_sectors, got, &why);
			if (k == 0) {
				continue;
			}
			if (found++ == 0) {
				memcpy(first, got, k * sizeof(*got));
				first_n = k;
			} else if (k != first_n || memcmp(first, got, k * sizeof(*got)) != 0) {
				why = "two different copies of the metadata";
				found = 0;
				goto out;
			}
		}
	}
	if (found == 0) {
		if (why == NULL) {
			why = "no lp_metadata with a system_gsi";
		}
		goto out;
	}
	for (uint32_t x = 0; x < first_n; x++) {
		total += first[x].count * 512;
	}
	/* the loader counts the image in whole blocks of 4096 (dsu_bytes / 4096): a tail of less than one is not in its entry */
	if (total < ufs_part_bytes(ufs_dsu_part) || total - ufs_part_bytes(ufs_dsu_part) >= 4096) {
		why = "its extents do not add up to the loader's entry for the image";
		found = 0;
		goto out;
	}
	ext = kalloc_data(first_n * sizeof(*ext), Z_WAITOK);
	if (ext == NULL) {
		why = "no memory";
		found = 0;
		goto out;
	}
	base = ufs_page->part[data].start_lba * 4096;
	total = 0;
	for (uint32_t x = 0; x < first_n; x++) {
		if (first[x].count == 0) {
			continue;               /* (an empty one adds nothing to the image) */
		}
		ext[m].image_at = total;
		ext[m].unit_at = base + first[x].sector * 512;
		ext[m].len = first[x].count * 512;
		unaligned += (first[x].sector % 8) != 0 || (first[x].count % 8) != 0;
		total += ext[m].len;
		m++;
	}
	/* (core8) no two extents on the same blocks of the unit: an image's never are, and a write through one would be through both */
	if (m > 1) {
		struct ufs_dsu_extent *sorted = kalloc_data(m * sizeof(*sorted), Z_WAITOK);

		if (sorted == NULL) {
			why = "no memory";
			found = 0;
			goto out;
		}
		memcpy(sorted, ext, m * sizeof(*sorted));
		/* (a shell sort: the kernel exports no qsort to drivers) */
		for (uint32_t gap = m / 2; gap > 0; gap /= 2) {
			for (uint32_t i = gap; i < m; i++) {
				struct ufs_dsu_extent t = sorted[i];
				uint32_t j = i;

				for (; j >= gap && ufs_extent_order(&sorted[j - gap], &t) > 0; j -= gap) {
					sorted[j] = sorted[j - gap];
				}
				sorted[j] = t;
			}
		}
		for (uint32_t x = 1; x < m && why == NULL; x++) {
			if (sorted[x - 1].unit_at + sorted[x - 1].len > sorted[x].unit_at) {
				why = "two of its extents overlap on the unit";
			}
		}
		kfree_data(sorted, m * sizeof(*sorted));
		if (why != NULL) {
			found = 0;
			goto out;
		}
	}
	ufs_dsu_ext = ext;
	ufs_dsu_n = m;
	ufs_dsu_bytes = ufs_part_bytes(ufs_dsu_part);
	good = m != 0;
	printf("ufs: dsu: %s, the DSU image: %u extents in userdata (%llu copies of the metadata, all the same; %llu geometry "
	    "blocks seen), %llu bytes, the first at byte %llu of userdata's unit; %u not on 4 KB boundaries\n",
	    ufs_page->part[ufs_dsu_part].name, m, found, seen, ufs_dsu_bytes, m ? ext[0].unit_at : 0, unaligned);
out:
	if (!good) {
		printf("ufs: dsu: the image's extents are not known here: %s (%llu geometry blocks seen)\n", why ? why : "none", seen);
		if (ext != NULL && ufs_dsu_ext != ext) {
			kfree_data(ext, first_n * sizeof(*ext));
		}
	}
	if (w != NULL) {
		kfree_data(w, window);
	}
	if (got != NULL) {
		kfree_data(got, UFS_DSU_MAX_EXTENTS * sizeof(*got));
	}
	if (first != NULL) {
		kfree_data(first, UFS_DSU_MAX_EXTENTS * sizeof(*first));
	}
	return good;
}

/*
 * After ufs_native_map: the DSU image on userdata's logical unit, read through its extents. true if there is no DSU
 * image, or ufs_hci4 is not given (as before: the image is not this kernel's to read), or it is mapped now.
 */
static bool
ufs_dsu_map(void)
{
	uint32_t data = ufs_entry("userdata");

	if (!ufs_hci4 || ufs_dsu_part == BLOCK_MAX_PARTS) {
		return true;
	}
	if (ufs_dsu_ext == NULL || ufs_dsu_n == 0 || data == BLOCK_MAX_PARTS || ufs_lun[data] == 0xff) {
		printf("ufs: native: %s (the DSU image): userdata is not on a unit read here, or its extents are not known\n",
		    ufs_page->part[ufs_dsu_part].name);
		return false;
	}
	ufs_dsu_lun = ufs_lun[data];
	ufs_lun_offset[ufs_dsu_part] = 0;       /* (not used: its reads go through the extents) */
	ufs_dsu_native = true;
	ufs_lun[ufs_dsu_part] = ufs_dsu_lun;
	printf("ufs: native: %s (the DSU image) is read through its %u extents on LUN %u, userdata's\n",
	    ufs_page->part[ufs_dsu_part].name, ufs_dsu_n, ufs_dsu_lun);
	return true;
}

/* ufs_native_map, and with ufs_hci4 the wait before it and the DSU image after it: all, or this kernel's list out again */
static bool
ufs_native_map_all(void)
{
	if (ufs_hci4 && ufs_hci4_wait != 0) {
		printf("ufs: native: ufs_hci4=1: %u s before this kernel's list goes in (ufs_hci4_wait=)\n", ufs_hci4_wait);
		IOSleep(ufs_hci4_wait * 1000);
	}
	if (!ufs_native_map(true)) {
		return false;
	}
	if (!ufs_dsu_map()) {
		ufs_native_out("the DSU image is not mapped");
		memset(ufs_lun, 0xff, sizeof(ufs_lun));
		ufs_dsu_native = false;
		return false;
	}
	return true;
}

/*
 * (core8, 2026-12-18) One plain read asked of the loader (block 1 of the first unit it lists, else of the first partition):
 * the command its UEFI driver runs last is then a read -- for the probe's look at UEFI's slot 0 (board/ufshc.c).
 */
static int
ufs_nudge(void)
{
	static uint8_t b[4096];
	uint32_t part = BLOCK_MAX_PARTS;

	for (int unit_only = 1; unit_only >= 0 && part == BLOCK_MAX_PARTS; unit_only--) {
		for (uint32_t i = 0; i < ufs_parts && part == BLOCK_MAX_PARTS; i++) {
			volatile struct loader_block_part *e = &ufs_page->part[i];

			if ((e->flags & BLOCK_PART_DSU) == 0 && e->block_size == 4096 && e->blocks > 1 &&
			    (!unit_only || (e->flags & BLOCK_PART_UNIT) != 0)) {
				part = i;
			}
		}
	}
	if (part == BLOCK_MAX_PARTS || ufshc_list_in()) {
		return ENXIO;
	}
	return ufs_read_mailbox(part, 4096, b, sizeof(b));
}

/* ---- (core8 stage 2) the units told without the loader: their GPTs, read natively, against the loader's table ---- */

/* a GPT entry's name (UTF-16LE, 36 letters) is name */
static bool
ufs_gpt_name_is(const uint8_t *e, const char *name)
{
	unsigned k = 0;

	for (; k < 36 && name[k] != 0; k++) {
		if (e[56 + 2 * k] != (uint8_t)name[k] || e[57 + 2 * k] != 0) {
			return false;
		}
	}
	return k < 36 ? e[56 + 2 * k] == 0 && e[57 + 2 * k] == 0 : name[k] == 0;
}

/*
 * ufs_own=1: this kernel's list in (with its proof), then every unit the loader lists taken to be LUN k and so only if
 * its GPT -- header and entries, each with its CRC -- read natively has every partition the loader's table puts on that
 * unit, by name, first block and size. Nothing is asked of the loader. All, or this kernel's list out again.
 */
#define UFS_GPT_ENTRIES_MAX     1024
static bool
ufs_native_map_own(void)
{
	uint32_t units[BLOCK_MAX_UNITS], n = 0, mask = 0;
	uint64_t ents_room = UFS_GPT_ENTRIES_MAX * 128;
	uint8_t *hdr = kalloc_data(4096, Z_WAITOK), *ents = kalloc_data(ents_room, Z_WAITOK), tmp[512];
	bool good = hdr != NULL && ents != NULL;

	memset(ufs_lun, 0xff, sizeof(ufs_lun));
	for (uint32_t i = 0; good && i < ufs_parts && n < BLOCK_MAX_UNITS; i++) {
		volatile struct loader_block_part *e = &ufs_page->part[i];

		if ((e->flags & BLOCK_PART_UNIT) != 0 && e->unit < 8 && e->block_size == 4096) {
			units[n++] = i;
			mask |= 1u << e->unit;
		}
	}
	if (n == 0) {
		printf("ufs: own: the loader lists no unit of 4096-byte blocks\n");
		good = false;
	}
	ufshc_set_luns(mask);
	if (good && ufs_native_in(true) != 0) {
		good = false;
	}
	for (uint32_t k = 0; good && k < n; k++) {
		uint8_t lun = (uint8_t)ufs_page->part[units[k]].unit;
		uint32_t hsize, count, esize, listed = 0, matched = 0;
		uint64_t elba, ebytes;
		const char *why = NULL;

		if (ufshc_read(lun, 4096, hdr, 4096) != 0) {
			why = "its block 1 could not be read";
		} else if (memcmp(hdr, "EFI PART", 8) != 0) {
			why = "no GPT header in its block 1";
		} else if ((hsize = ufs_le32(hdr + 12)) < 92 || hsize > sizeof(tmp) || ufs_le64(hdr + 24) != 1) {
			why = "a GPT header not as GPT headers are";
		} else {
			memcpy(tmp, hdr, hsize);
			memset(tmp + 16, 0, 4);
			if (crc32(0, tmp, hsize) != ufs_le32(hdr + 16)) {
				why = "its GPT header's CRC is wrong";
			}
		}
		if (why == NULL) {
			elba = ufs_le64(hdr + 72);
			count = ufs_le32(hdr + 80);
			esize = ufs_le32(hdr + 84);
			ebytes = (uint64_t)count * esize;
			if (esize != 128 || count == 0 || count > UFS_GPT_ENTRIES_MAX || elba < 2 || elba > (1ULL << 32)) {
				why = "its GPT's entries are not as expected";
			} else if (ufshc_read(lun, elba * 4096, ents, (ebytes + 4095) & ~4095ULL) != 0) {
				why = "its GPT's entries could not be read";
			} else if (crc32(0, ents, (size_t)ebytes) != ufs_le32(hdr + 88)) {
				why = "its GPT's entries' CRC is wrong";
			}
		}
		for (uint32_t i = 0; why == NULL && i < ufs_parts; i++) {
			volatile struct loader_block_part *p = &ufs_page->part[i];
			char name[36];
			bool found = false;

			if ((p->flags & (BLOCK_PART_UNIT | BLOCK_PART_DSU)) != 0 || p->unit != ufs_page->part[units[k]].unit) {
				continue;
			}
			listed++;
			memcpy(name, (const void *)p->name, sizeof(name));
			name[sizeof(name) - 1] = 0;
			for (uint32_t x = 0; x < count && !found; x++) {
				const uint8_t *g = ents + (uint64_t)x * esize;
				uint64_t first = ufs_le64(g + 32), last = ufs_le64(g + 40);

				found = ufs_gpt_name_is(g, name) && first == p->start_lba && last >= first && last - first + 1 == p->blocks;
			}
			if (!found) {
				printf("ufs: own: %s: not in LUN %u's GPT at blocks %llu..%llu as the loader lists it\n", name, lun,
				    p->start_lba, p->start_lba + p->blocks - 1);
				why = "a partition the loader lists for it is not in its GPT as listed";
			} else {
				matched++;
			}
		}
		if (why != NULL) {
			printf("ufs: own: %s is not known to be LUN %u: %s\n", ufs_page->part[units[k]].name, lun, why);
			good = false;
		} else {
			printf("ufs: own: %s is LUN %u: its GPT, read natively (CRCs right), has all %u partitions the loader lists for it, "
			    "at the same blocks\n", ufs_page->part[units[k]].name, lun, matched);
		}
		(void)listed;
	}
	if (good) {
		for (uint32_t i = 0; i < ufs_parts; i++) {
			volatile struct loader_block_part *e = &ufs_page->part[i];

			if (e->unit < 8 && (mask & (1u << e->unit)) && e->block_size == 4096 && (e->flags & BLOCK_PART_DSU) == 0) {
				ufs_lun[i] = (uint8_t)e->unit;
				ufs_lun_offset[i] = e->start_lba * 4096;
			}
		}
		ufs_native_luns = n;
	} else {
		if (ufshc_list_in()) {
			ufs_native_out("own: the units could not be told");
		}
		memset(ufs_lun, 0xff, sizeof(ufs_lun));
	}
	if (hdr != NULL) {
		kfree_data(hdr, 4096);
	}
	if (ents != NULL) {
		kfree_data(ents, ents_room);
	}
	return good;
}

/* ---- (core8 stage 2) the UFS log window (ufs_klog, see ufs_nw above) ---- */

#define UFS_KLOG_PART           "boot_b"
#define UFS_KLOG_PART_BYTES     (96ULL << 20)
#define UFS_KLOG_AT             (88ULL << 20)
#define UFS_KLOG_BYTES          (2ULL << 20)
#define UFS_KLOG_HEAD           (256u << 10)
#define UFS_KLOG_RING           (1024u << 10)
#define UFS_KLOG_USED           (4096u + UFS_KLOG_HEAD + UFS_KLOG_RING)         /* 321 blocks of the window's 512 */
#define UFS_KLOG_MAGIC          "IOSHKLG1"

/* block 0 of the window (little endian); then the head (blocks 1..64), then the ring (65..320) */
struct ufs_klog_header {
	char magic[8];
	uint32_t version, header_bytes;
	uint64_t boot_id, seq;
	uint32_t head_size, ring_size, head_len, ring_at;
	uint32_t wrapped, state;                /* 1: the run going on (or it stopped without saying); 2: it ended in order */
	uint64_t uptime_ms, written;            /* blocks written so far this run */
	uint32_t reserved, crc;                 /* crc32 of the header with this field 0 */
};

/* osfmk/arm64/loader_return.c's loader_live, as far as the log goes (the same layout; its magic looked at first) */
struct loader_live {
	uint64_t magic;
	uint64_t heartbeat;
	const char *log;
	const uint32_t *log_len;
	const uint32_t *log_ring_at;
	const bool *log_wrapped;
	uint64_t log_head, log_ring;
};
extern struct loader_live loader_live;

static uint8_t *ufs_klog_prev, *ufs_klog_shadow, *ufs_klog_stage;
static uint32_t ufs_klog_prev_len;
static uint32_t ufs_klog_part = BLOCK_MAX_PARTS;
static uint8_t ufs_klog_lun;
static uint64_t ufs_klog_lba, ufs_klog_boot, ufs_klog_seq, ufs_klog_written, ufs_klog_rounds, ufs_klog_errors, ufs_klog_skipped;
static uint64_t ufs_klog_would;                  /* (ufs_klog=2) blocks a round would have written */
static bool ufs_klog_writing;
static LCK_MTX_DECLARE(ufs_klog_mtx, &ufs_lck_grp);

static uint32_t
ufs_klog_crc(const struct ufs_klog_header *h)
{
	struct ufs_klog_header c = *h;

	c.crc = 0;
	return crc32(0, &c, sizeof(c));
}

/* why the window's bytes w (UFS_KLOG_BYTES) are not to be written over, or NULL; *ours: they are this log's */
static const char *
ufs_klog_classify(const uint8_t *w, bool *ours)
{
	struct ufs_klog_header h;
	bool zero = true;

	*ours = false;
	for (uint64_t i = 0; i < UFS_KLOG_BYTES && zero; i++) {
		zero = w[i] == 0;
	}
	if (zero) {
		return NULL;
	}
	memcpy(&h, w, sizeof(h));
	if (memcmp(h.magic, UFS_KLOG_MAGIC, 8) != 0) {
		return "not blank, and not this log's";
	}
	if (h.version != 1 || h.header_bytes != sizeof(h) || h.crc != ufs_klog_crc(&h) || h.head_size != UFS_KLOG_HEAD ||
	    h.ring_size != UFS_KLOG_RING || h.head_len > UFS_KLOG_HEAD || h.ring_at >= UFS_KLOG_RING) {
		return "this log's mark, but not its header";
	}
	for (uint64_t i = sizeof(h); i < 4096; i++) {
		if (w[i] != 0) {
			return "this log's header, and something else in its block";
		}
	}
	for (uint64_t i = UFS_KLOG_USED; i < UFS_KLOG_BYTES; i++) {
		if (w[i] != 0) {
			return "this log's header, and something else past what it uses";
		}
	}
	*ours = true;
	return NULL;
}

/* the previous run's log, kept: what it said, and its last words */
static void
ufs_klog_keep_previous(const uint8_t *w)
{
	const struct ufs_klog_header *h = (const void *)w;
	const char *ring = (const char *)w + 4096 + UFS_KLOG_HEAD;
	static char tail[1025];
	uint32_t have = h->wrapped ? UFS_KLOG_RING : h->ring_at, n = have < 1024 ? have : 1024;

	ufs_klog_prev = kalloc_data(UFS_KLOG_USED, Z_WAITOK);
	if (ufs_klog_prev != NULL) {
		memcpy(ufs_klog_prev, w, UFS_KLOG_USED);
		ufs_klog_prev_len = UFS_KLOG_USED;
	}
	/* the last n bytes of the ring, oldest first, its write position where it was */
	for (uint32_t i = 0; i < n; i++) {
		uint32_t at = (h->ring_at + UFS_KLOG_RING - n + i) % UFS_KLOG_RING;

		tail[i] = ring[at] != 0 ? ring[at] : ' ';
	}
	tail[n] = 0;
	printf("ufs: klog: the previous run's log is in the window (boot %llx, %llu rounds, %u s, %s): kern.hakios.ufs_klog_prev; "
	    "its last words:\n%s\nufs: klog: (end of the previous run's last words)\n", h->boot_id, h->seq, (uint32_t)(h->uptime_ms / 1000),
	    h->state == 2 ? "it ended in order" : "it did NOT say it ended: a hang, a panic or a reset", tail);
}

static int
ufs_sysctl_klog_prev(__unused struct sysctl_oid *oidp, __unused void *arg1, __unused int arg2, struct sysctl_req *req)
{
	if (ufs_klog_prev == NULL) {
		return ENOENT;
	}
	return SYSCTL_OUT(req, ufs_klog_prev, ufs_klog_prev_len);
}
SYSCTL_PROC(_kern_hakios, OID_AUTO, ufs_klog_prev, CTLTYPE_OPAQUE | CTLFLAG_RD | CTLFLAG_LOCKED, NULL, 0, ufs_sysctl_klog_prev, "S",
    "the previous run's UFS log window (ufs_klog): a header block, the head, the ring");

/*
 * The window found and looked at (this kernel's list in, boot_b's unit mapped): its place, and that it is blank or this
 * log's. false: no window this run (said).
 */
static bool
ufs_klog_prepare(struct ufshc_window *w)
{
	uint32_t part = ufs_entry(UFS_KLOG_PART);
	const char *why = NULL;
	uint8_t *buf = NULL;
	bool ours = false;

	if (loader_live.magic != 0x214556494c554e58ULL || loader_live.log == NULL || loader_live.log_len == NULL ||
	    loader_live.log_ring_at == NULL || loader_live.log_wrapped == NULL || loader_live.log_head != UFS_KLOG_HEAD ||
	    loader_live.log_ring != UFS_KLOG_RING) {
		why = "the kernel's live log is not as this window keeps it";
	} else if (part == BLOCK_MAX_PARTS) {
		why = "no " UFS_KLOG_PART " partition";
	} else if (ufs_page->part[part].block_size != 4096 || ufs_part_bytes(part) != UFS_KLOG_PART_BYTES ||
	    (ufs_page->part[part].flags & (BLOCK_PART_UNIT | BLOCK_PART_DSU)) != 0) {
		why = UFS_KLOG_PART " is not the menu's 96 MiB partition of 4096-byte blocks";
	} else if (ufs_lun[part] == 0xff || !ufshc_list_in()) {
		why = "its unit is not read by this kernel's own driver";
	} else if ((buf = kalloc_data(UFS_KLOG_BYTES, Z_WAITOK)) == NULL) {
		why = "no memory";
	} else if (ufs_read_native(part, UFS_KLOG_AT, buf, UFS_KLOG_BYTES) != 0) {
		why = "the window could not be read";
	} else {
		why = ufs_klog_classify(buf, &ours);
	}
	if (why == NULL && ours) {
		ufs_klog_keep_previous(buf);
	}
	if (why == NULL) {
		ufs_klog_shadow = kalloc_data(UFS_KLOG_USED, Z_WAITOK);
		ufs_klog_stage = kalloc_data(UFS_KLOG_USED, Z_WAITOK);
		if (ufs_klog_shadow == NULL || ufs_klog_stage == NULL) {
			why = "no memory";
		} else {
			memcpy(ufs_klog_shadow, buf, UFS_KLOG_USED);    /* (what the window holds now) */
		}
	}
	if (buf != NULL) {
		kfree_data(buf, UFS_KLOG_BYTES);
	}
	if (why != NULL) {
		printf("ufs: klog: no log window this run: %s (bytes %llu..%llu of " UFS_KLOG_PART ")\n", why, UFS_KLOG_AT,
		    UFS_KLOG_AT + UFS_KLOG_BYTES - 1);
		return false;
	}
	ufs_klog_part = part;
	ufs_klog_lun = ufs_lun[part];
	ufs_klog_lba = (ufs_lun_offset[part] + UFS_KLOG_AT) / 4096;
	ufs_klog_boot = mach_absolute_time();
	w->lun = ufs_klog_lun;
	w->first = ufs_klog_lba;
	w->blocks = UFS_KLOG_BYTES / 4096;
	printf("ufs: klog: the window is bytes %llu..%llu of " UFS_KLOG_PART " (LUN %u, blocks %llu..%llu): %s; %s\n", UFS_KLOG_AT,
	    UFS_KLOG_AT + UFS_KLOG_BYTES - 1, ufs_klog_lun, ufs_klog_lba, ufs_klog_lba + w->blocks - 1, ours ? "this log's, from a run "
	    "before" : "blank", ufs_klog == 1 ? "written every few seconds" : "ufs_klog=2: looked at only, never written");
	return true;
}

/* one round: the live log as the window would hold it, the blocks that changed written (or counted), the header last */
static void
ufs_klog_round(uint32_t state)
{
	struct ufs_klog_header h;
	uint32_t len, head_len, ring_at, wrapped, changed = 0;
	uint64_t now_ns;
	int error = 0;

	if (ufs_klog_part == BLOCK_MAX_PARTS || ufs_klog_stage == NULL) {
		return;
	}
	len = *loader_live.log_len;
	ring_at = *loader_live.log_ring_at;
	wrapped = *loader_live.log_wrapped;
	head_len = len < UFS_KLOG_HEAD ? len : UFS_KLOG_HEAD;
	if (ring_at >= UFS_KLOG_RING) {
		ring_at = 0;
	}
	memset(ufs_klog_stage, 0, UFS_KLOG_USED);
	memcpy(ufs_klog_stage + 4096, loader_live.log, head_len);
	if (len > UFS_KLOG_HEAD || wrapped) {
		memcpy(ufs_klog_stage + 4096 + UFS_KLOG_HEAD, loader_live.log + UFS_KLOG_HEAD, wrapped ? UFS_KLOG_RING : ring_at);
	}
	/* the blocks after the header that changed, in runs */
	for (uint32_t b = 1; b < UFS_KLOG_USED / 4096 && error == 0;) {
		uint32_t run = 0;

		while (b + run < UFS_KLOG_USED / 4096 && memcmp(ufs_klog_stage + (b + run) * 4096, ufs_klog_shadow + (b + run) * 4096, 4096) != 0) {
			run++;
		}
		if (run == 0) {
			b++;
			continue;
		}
		changed += run;
		if (ufs_klog_writing) {
			error = ufshc_write(ufs_klog_lun, ufs_klog_lba + b, ufs_klog_stage + (uint64_t)b * 4096, run);
			if (error == 0) {
				memcpy(ufs_klog_shadow + (uint64_t)b * 4096, ufs_klog_stage + (uint64_t)b * 4096, (size_t)run * 4096);
				ufs_klog_written += run;
			}
		} else {
			ufs_klog_would += run;
			memcpy(ufs_klog_shadow + (uint64_t)b * 4096, ufs_klog_stage + (uint64_t)b * 4096, (size_t)run * 4096);
		}
		b += run;
	}
	/* the header last: what is written before it is what it says */
	if (error == 0 && (changed != 0 || state == 2 || ufs_klog_seq == 0)) {
		absolutetime_to_nanoseconds(mach_absolute_time() - ufs_klog_boot, &now_ns);
		memset(&h, 0, sizeof(h));
		memcpy(h.magic, UFS_KLOG_MAGIC, 8);
		h.version = 1;
		h.header_bytes = sizeof(h);
		h.boot_id = ufs_klog_boot;
		h.seq = ufs_klog_seq + 1;
		h.head_size = UFS_KLOG_HEAD;
		h.ring_size = UFS_KLOG_RING;
		h.head_len = head_len;
		h.ring_at = ring_at;
		h.wrapped = wrapped;
		h.state = state;
		h.uptime_ms = now_ns / 1000000;
		h.written = ufs_klog_written + 1;
		h.crc = ufs_klog_crc(&h);
		memcpy(ufs_klog_stage, &h, sizeof(h));
		if (ufs_klog_writing) {
			error = ufshc_write(ufs_klog_lun, ufs_klog_lba, ufs_klog_stage, 1);
			if (error == 0) {
				error = ufshc_sync(ufs_klog_lun);
			}
			if (error == 0) {
				memcpy(ufs_klog_shadow, ufs_klog_stage, 4096);
				ufs_klog_written++;
				ufs_klog_seq++;
			}
		} else {
			ufs_klog_would++;
			ufs_klog_seq++;
		}
	}
	ufs_klog_rounds++;
	if (error == ENXIO) {
		ufs_klog_skipped++;             /* (this kernel's list out for a write through the loader: the next round) */
	} else if (error != 0 && ufs_klog_errors++ < 4) {
		printf("ufs: klog: a round failed (%d): the next one tries again\n", error);
	}
	if (!ufs_klog_writing && (ufs_klog_rounds <= 3 || ufs_klog_rounds % 60 == 0)) {
		printf("ufs: klog (ufs_klog=2): round %llu would have written %u blocks and the header (%llu blocks so far); nothing "
		    "written\n", ufs_klog_rounds, changed, ufs_klog_would);
	}
}

static void
ufs_klog_thread(__unused void *arg, __unused wait_result_t wr)
{
	for (;;) {
		IOSleep(ufs_klog_secs * 1000);
		if (ufs_closing) {
			return;
		}
		lck_mtx_lock(&ufs_klog_mtx);
		ufs_klog_round(1);
		lck_mtx_unlock(&ufs_klog_mtx);
	}
}

/* the run ending in order: one round more, saying so */
static void
ufs_klog_final(void)
{
	if (ufs_klog_part == BLOCK_MAX_PARTS) {
		return;
	}
	lck_mtx_lock(&ufs_klog_mtx);
	ufs_klog_round(2);
	lck_mtx_unlock(&ufs_klog_mtx);
	printf("ufs: klog: %llu rounds, %llu blocks written%s, %llu rounds skipped (the list out), %llu failed\n", ufs_klog_rounds,
	    ufs_klog_written, ufs_klog_writing ? "" : " (ufs_klog=2: none, only counted)", ufs_klog_skipped, ufs_klog_errors);
}

/* ---- (core8 stage 2) the windows, the modes ---- */

/* the var store's windows: the DSU image past write_first on userdata's unit, cut by the extents, checked and sorted */
static bool
ufs_plan_make(const char **why)
{
	uint32_t data = ufs_entry("userdata"), n = 0;
	uint64_t from = ufs_write_first * 4096, first_ok, end_ok;
	struct ufshc_window *w;

	if (data == BLOCK_MAX_PARTS || ufs_dsu_n == 0 || ufs_dsu_n > 8192 || from >= ufs_dsu_bytes) {
		*why = "no extents to make windows of";
		return false;
	}
	first_ok = ufs_page->part[data].start_lba;
	end_ok = first_ok + ufs_page->part[data].blocks;
	w = kalloc_data(ufs_dsu_n * sizeof(*w), Z_WAITOK);
	if (w == NULL) {
		*why = "no memory";
		return false;
	}
	for (uint32_t x = 0; x < ufs_dsu_n; x++) {
		const struct ufs_dsu_extent *e = &ufs_dsu_ext[x];
		uint64_t lo = from > e->image_at ? from : e->image_at;
		uint64_t hi = ufs_dsu_bytes < e->image_at + e->len ? ufs_dsu_bytes : e->image_at + e->len;
		uint64_t at, len;

		if (lo >= hi) {
			continue;
		}
		at = e->unit_at + (lo - e->image_at);
		len = hi - lo;
		if (at % 4096 != 0 || len % 4096 != 0) {
			*why = "a piece of the store is not whole 4096-byte blocks of the unit";
			kfree_data(w, ufs_dsu_n * sizeof(*w));
			return false;
		}
		if (at / 4096 < first_ok || at / 4096 + len / 4096 > end_ok) {
			*why = "a piece of the store is not inside userdata";
			kfree_data(w, ufs_dsu_n * sizeof(*w));
			return false;
		}
		w[n].lun = ufs_dsu_lun;
		w[n].first = at / 4096;
		w[n].blocks = len / 4096;
		n++;
	}
	if (n == 0 || (*why = ufshc_windows_check(w, n)) != NULL) {
		if (n == 0) {
			*why = "the store has no blocks";
		}
		kfree_data(w, ufs_dsu_n * sizeof(*w));
		return false;
	}
	ufs_plan = w;
	ufs_plan_n = n;
	{
		uint64_t blocks = 0;

		for (uint32_t i = 0; i < n; i++) {
			blocks += w[i].blocks;
		}
		ufs_say("ufs: nw: the store's windows: %u on LUN %u, %llu blocks (%llu MB) -- darwin from its block %llu to its end, "
		    "and nothing of the system volume before it\n", n, ufs_dsu_lun, blocks, blocks * 4096 >> 20, ufs_write_first);
	}
	return true;
}

/* after the mapping (this kernel's list in): the modes asked for, each taken or said why not */
static void
ufs_stage2_setup(void)
{
	struct ufshc_window klog_w = { 0 }, *all;
	bool var_ok = ufs_write_part >= 0 && (uint32_t)ufs_write_part == ufs_dsu_part && ufs_dsu_native;
	uint32_t n = 0;

	if (ufs_nw > 2) {
		ufs_nw = 0;
	}
	if (ufs_nw != 0 || ufs_nwr != 0) {
		const char *why = NULL;

		if (!var_ok) {
			why = "darwin takes no writes this run (ufs_write=1), or the DSU image is not mapped";
		} else {
			(void)ufs_plan_make(&why);
		}
		if (why != NULL) {
			ufs_say("ufs: nw: off: %s\n", why);
			ufs_nw = ufs_nwr = 0;
		}
	}
	if (ufs_klog > 2) {
		ufs_klog = 0;
	}
	if (ufs_klog != 0 && !ufs_klog_prepare(&klog_w)) {
		ufs_klog = 0;
	}
	n = (ufs_nwr ? ufs_plan_n : 0) + (ufs_klog == 1 ? 1 : 0);
	if (n != 0) {
		all = kalloc_data(n * sizeof(*all), Z_WAITOK);
		if (all != NULL) {
			if (ufs_nwr) {
				memcpy(all, ufs_plan, ufs_plan_n * sizeof(*all));
			}
			if (ufs_klog == 1) {
				all[n - 1] = klog_w;
			}
		}
		if (all == NULL || ufshc_windows_set(all, n) != 0) {
			printf("ufs: core8: the write windows were not taken: no native write this run\n");
			ufs_nwr = 0;
			if (ufs_klog == 1) {
				ufs_klog = 2;           /* (looked at and counted, not written) */
			}
		} else {
			ufshc_writes_enable(true);
			ufs_nwr_on = ufs_nwr != 0;
			ufs_klog_writing = ufs_klog == 1;
		}
		if (all != NULL) {
			kfree_data(all, n * sizeof(*all));
		}
	}
	if (ufs_klog != 0) {
		thread_t thread;

		if (kernel_thread_start(ufs_klog_thread, NULL, &thread) == KERN_SUCCESS) {
			thread_deallocate(thread);
		}
	}
	if (ufs_restore_call == NULL) {
		ufs_restore_call = thread_call_allocate(ufs_restore_fire, NULL);
	}
	printf("ufs: core8: writes through the loader%s%s; native writes %s; log window %s\n", ufs_nw == 1 ? ", each one's native "
	    "write computed (ufs_nw=1, dry run)" : "", ufs_nw == 2 ? ", each read back natively (ufs_nw=2, shadow)" : "",
	    ufs_nwr_on ? "ON for the store (ufs_nwr=1)" : "off", ufs_klog == 1 ? "written (ufs_klog=1)" : ufs_klog == 2 ?
	    "looked at only (ufs_klog=2)" : "off");
}

/*
 * ufs_own=1: everything without the loader's mailbox -- the units told natively, the DSU image's metadata read natively.
 * true: this kernel's list is in, the partitions mapped; false (*why): the list is out again.
 */
static bool
ufs_own_start(const char **why)
{
	if (ufs_poller && ufs_hci4_wait != 0) {
		/* (core 0 is the loader's, and keeps UEFI's interrupts for its first 24 s: see ufs_hci4_wait) */
		printf("ufs: own: %u s before this kernel's list goes in (ufs_hci4_wait=)\n", ufs_hci4_wait);
		IOSleep(ufs_hci4_wait * 1000);
	}
	if (!ufs_native_map_own()) {
		*why = "the units could not be told by their GPTs read natively";
		return false;
	}
	if (!ufs_dsu_find(ufs_read_native)) {
		*why = "the DSU image's extents could not be read natively";
	} else if (!ufs_dsu_map()) {
		*why = "the DSU image could not be mapped";
	} else {
		return true;
	}
	ufs_native_out("own: not taken");
	memset(ufs_lun, 0xff, sizeof(ufs_lun));
	ufs_dsu_native = false;
	return false;
}

/*
 * ufs_native_check=1: what this kernel's own driver reads is what the loader reads, byte for
 * byte. Spans are read a batch at a time, first all through the loader (UEFI's list in), then
 * all here (this kernel's list in, proved), and compared.
 */
struct ufs_span {
	uint32_t part;
	uint64_t offset, len;
};

#define UFS_CMP_BUFFER      (32u << 20)

static uint8_t *ufs_cmp_x, *ufs_cmp_y;
static uint64_t ufs_cmp_mailbox_ns, ufs_cmp_native_ns, ufs_cmp_bytes, ufs_cmp_spans, ufs_cmp_differ, ufs_cmp_failed;

static bool
ufs_compare_batch(const struct ufs_span *s, uint32_t n, const char *what, bool quiet)
{
	uint64_t at, t, ns, hx = 0xcbf29ce484222325ULL, hy = hx, bytes = 0, mailbox_ns, native_ns;
	bool same = true;
	int e = 0;

	t = mach_absolute_time();
	if (ufs_native_out("the loader reads, to compare") != 0) {
		e = EIO;
	}
	at = 0;
	for (uint32_t i = 0; e == 0 && i < n; at += s[i].len, i++) {
		e = ufs_read_mailbox(s[i].part, s[i].offset, ufs_cmp_x + at, s[i].len);
	}
	absolutetime_to_nanoseconds(mach_absolute_time() - t, &mailbox_ns);
	t = mach_absolute_time();
	if (e == 0 && ufs_native_in(true) != 0) {
		e = EIO;
	}
	at = 0;
	for (uint32_t i = 0; e == 0 && i < n; at += s[i].len, i++) {
		e = ufs_read_native(s[i].part, s[i].offset, ufs_cmp_y + at, s[i].len);
	}
	absolutetime_to_nanoseconds(mach_absolute_time() - t, &native_ns);
	ufs_cmp_mailbox_ns += mailbox_ns;
	ufs_cmp_native_ns += native_ns;
	if (e != 0) {
		printf("ufs: native check: %s: a read failed (%d): STOP\n", what, e);
		ufs_cmp_failed++;
		return false;
	}
	at = 0;
	for (uint32_t i = 0; i < n; i++) {
		if (memcmp(ufs_cmp_x + at, ufs_cmp_y + at, s[i].len) != 0) {
			uint64_t k = 0;

			while (ufs_cmp_x[at + k] == ufs_cmp_y[at + k]) {
				k++;
			}
			printf("ufs: native check: %s %s: DIFFERENT at byte %llu (%02x through the loader, %02x here): STOP\n",
			    ufs_page->part[s[i].part].name, what, s[i].offset + k, ufs_cmp_x[at + k], ufs_cmp_y[at + k]);
			same = false;
			ufs_cmp_differ++;
		}
		hx = ufs_fnv(hx, ufs_cmp_x + at, s[i].len);
		hy = ufs_fnv(hy, ufs_cmp_y + at, s[i].len);
		at += s[i].len;
		bytes += s[i].len;
	}
	ufs_cmp_spans += n;
	ufs_cmp_bytes += bytes;
	if (!quiet || !same) {
		printf("ufs: native check: %s %s: %u span(s), %llu bytes from %llu: %s (fnv %llx / %llx); loader %llu ms, here "
		    "%llu ms (switches included)\n", ufs_page->part[s[0].part].name, what, n, bytes, s[0].offset,
		    same ? "the same" : "NOT THE SAME", hx, hy, mailbox_ns / 1000000, native_ns / 1000000);
	}
	return same;
}

/* Bytes [offset, offset + len) of an entry, compared a buffer at a time; FNV-1a of the first ref bytes too */
static bool
ufs_compare(uint32_t part, uint64_t offset, uint64_t len, uint64_t ref, const char *what)
{
	uint64_t done = 0, href = 0xcbf29ce484222325ULL;
	bool same = true;

	while (done < len && same) {
		struct ufs_span s = { part, offset + done, len - done < UFS_CMP_BUFFER ? len - done : UFS_CMP_BUFFER };

		same = ufs_compare_batch(&s, 1, what, true);
		if (same && ref > done) {
			href = ufs_fnv(href, ufs_cmp_x, ref - done < s.len ? ref - done : s.len);
		}
		done += s.len;
	}
	printf("ufs: native check: %s %s: %llu bytes from %llu: %s%s", ufs_page->part[part].name, what, done, offset,
	    same ? "the same" : "NOT THE SAME", ref ? "" : "\n");
	if (ref) {
		printf("; fnv %llx over the first %llu bytes (the loader's own survey hashes them)\n", href, ref);
	}
	return same;
}

static void
ufs_native_check(void)
{
	uint8_t *h = kalloc_data(4096, Z_WAITOK);
	uint32_t part;
	bool going = true;

	ufs_cmp_x = kalloc_data(UFS_CMP_BUFFER, Z_WAITOK);
	ufs_cmp_y = kalloc_data(UFS_CMP_BUFFER, Z_WAITOK);
	if (h == NULL || ufs_cmp_x == NULL || ufs_cmp_y == NULL) {
		printf("ufs: native check: no memory\n");
		return;
	}
	printf("ufs: native check: through the loader and through this kernel's own driver, compared\n");
	/* every unit's GPT: protective MBR, header, table; the backup table and header at the end */
	for (uint32_t i = 0; going && i < ufs_parts; i++) {
		volatile struct loader_block_part *e = &ufs_page->part[i];
		uint64_t entries_lba, count, size, table, alt, alt_entries;
		uint32_t want, got, header_size;

		if ((e->flags & BLOCK_PART_UNIT) == 0 || ufs_lun[i] == 0xff) {
			continue;
		}
		if (ufs_native_out("the loader reads, to compare") != 0 || ufs_read_mailbox(i, 4096, h, 4096) != 0) {
			going = false;
			break;
		}
		entries_lba = *(uint64_t *)(h + 72);
		count = *(uint32_t *)(h + 80);
		size = *(uint32_t *)(h + 84);
		alt = *(uint64_t *)(h + 32);
		table = (count * size + 4095) / 4096;
		want = *(uint32_t *)(h + 16);
		*(uint32_t *)(h + 16) = 0;
		/* (the header's own size, read off the disk: 92 bytes at least and a block at most, or no sum is taken over it) */
		header_size = *(uint32_t *)(h + 12);
		got = header_size >= 92 && header_size <= 4096 ? crc32(0, h, header_size) : ~want;
		printf("ufs: native check: %s (LUN %u): GPT header crc %s (%x), table at block %llu, %llu entries of %llu bytes, "
		    "backup header at block %llu\n", e->name, ufs_lun[i], got == want ? "right" : "WRONG", got, entries_lba, count,
		    size, alt);
		going = ufs_compare(i, 0, (entries_lba + table) * 4096, 0, "GPT (MBR, header, table)");
		if (!going || alt >= e->blocks || ufs_native_out("the loader reads, to compare") != 0 ||
		    ufs_read_mailbox(i, alt * 4096, h, 4096) != 0 || memcmp(h, "EFI PART", 8) != 0 ||
		    (alt_entries = *(uint64_t *)(h + 72)) > alt) {
			printf("ufs: native check: %s: no backup GPT header at block %llu: STOP\n", e->name, alt);
			going = false;
			break;
		}
		going = ufs_compare(i, alt_entries * 4096, (alt + 1 - alt_entries) * 4096, 0, "backup GPT (table, header)");
	}
	/* the partitions there are images of, whole */
	for (part = 0; going && part < ufs_parts; part++) {
		if ((ufs_page->part[part].flags & BLOCK_PART_UNIT) || ufs_lun[part] == 0xff) {
			continue;
		}
		for (unsigned r = 0; going && r < sizeof(ufs_references) / sizeof(ufs_references[0]); r++) {
			if (ufs_is_reference((const char *)ufs_page->part[part].name, ufs_references[r].name)) {
				going = ufs_compare(part, 0, ufs_part_bytes(part), ufs_references[r].bytes, "whole");
			}
		}
	}
	/* super's geometry and metadata */
	if (going && (part = ufs_entry("super")) < BLOCK_MAX_PARTS && ufs_lun[part] != 0xff) {
		going = ufs_compare(part, 0, 8 << 20, 0, "first 8 MB (geometry, metadata)");
	}
	/* darwin: 32 spread megabytes, 256 scattered blocks, 32 pieces that begin and end inside a block */
	if (going && (part = ufs_entry("darwin")) < BLOCK_MAX_PARTS && ufs_lun[part] != 0xff) {
		struct ufs_span s[256];
		uint64_t bytes = ufs_part_bytes(part), seed = 0x9e3779b97f4a7c15ULL, total = 0;

		for (uint32_t k = 0; k < 32; k++) {
			s[k] = (struct ufs_span){ part, (bytes - (1 << 20)) / 32 * k / 4096 * 4096, 1 << 20 };
		}
		going = ufs_compare_batch(s, 32, "spread megabytes", false);
		for (uint32_t k = 0; k < 256; k++) {
			seed = seed * 6364136223846793005ULL + 1442695040888963407ULL;
			s[k] = (struct ufs_span){ part, (seed >> 16) % (bytes / 4096) * 4096, 4096 };
		}
		going = going && ufs_compare_batch(s, 256, "scattered blocks", false);
		for (uint32_t k = 0; k < 32; k++) {
			seed = seed * 6364136223846793005ULL + 1442695040888963407ULL;
			s[k] = (struct ufs_span){ part, (seed >> 16) % (bytes - (2 << 20)), 1 + (seed >> 40) % (512 << 10) };
			total += s[k].len;
		}
		going = going && ufs_compare_batch(s, 32, "unaligned pieces", false);
	}
	/*
	 * (core8) the DSU image through its extents: its first 64 MB (the container's superblock and what it points at first),
	 * then 64 KB across each of up to 256 seams between extents, spread over all of them -- where a wrong extent table
	 * shows first
	 */
	if (going && ufs_dsu_native && ufs_dsu_n != 0) {
		struct ufs_span s[256];
		uint32_t seams = ufs_dsu_n - 1, k = 0;

		going = ufs_compare(ufs_dsu_part, 0, ufs_dsu_bytes < (64ULL << 20) ? ufs_dsu_bytes : (64ULL << 20), 0,
		    "first 64 MB, through its extents");
		for (uint32_t i = 0; going && i < 256 && i < seams; i++) {
			uint32_t x = 1 + (seams <= 256 ? i : (uint32_t)((uint64_t)i * seams / 256));
			uint64_t at = ufs_dsu_ext[x].image_at, from = at > (32u << 10) ? at - (32u << 10) : 0;

			if (from >= ufs_dsu_bytes) {
				continue;       /* (a seam in the tail the loader's entry leaves out) */
			}
			s[k++] = (struct ufs_span){ ufs_dsu_part, from, ufs_dsu_bytes - from < (64u << 10) ? ufs_dsu_bytes - from : (64u << 10) };
		}
		if (going && k != 0) {
			going = ufs_compare_batch(s, k, "seams between extents", false);
		}
		printf("ufs: native check: %s through its %u extents: %s\n", ufs_page->part[ufs_dsu_part].name, ufs_dsu_n,
		    going ? "the same both ways" : "NOT THE SAME, or a read failed");
	}
	kfree_data(h, 4096);
	printf("ufs: native check %s: %llu spans, %llu bytes, %llu NOT THE SAME, %llu failed reads; through the loader %llu ms, "
	    "through this kernel's own driver %llu ms (list switches included)\n", going ? "done" : "STOPPED", ufs_cmp_spans,
	    ufs_cmp_bytes, ufs_cmp_differ, ufs_cmp_failed, ufs_cmp_mailbox_ns / 1000000, ufs_cmp_native_ns / 1000000);
	ufs_native_out("after the check");
	ufshc_report("after the check");
}

/*
 * ufs_native_bench=1 (with ufs_native=1): what the flash gives with N reads in flight -- N
 * threads each reading at random places of darwin, a size at a time -- MB/s and microseconds a
 * read, for 1, 2, 4, 8, 16 and 31 threads. Then back to the loader.
 */
struct ufs_nb {
	uint32_t part, size, per_thread;
	uint64_t span, seed;
	volatile uint32_t left;
	int error;
};

static void
ufs_nb_thread(void *arg, __unused wait_result_t wr)
{
	struct ufs_nb *nb = arg;
	uint8_t *buf = kalloc_data(nb->size, Z_WAITOK);
	uint64_t seed = os_atomic_add(&nb->seed, 0x9e3779b97f4a7c15ULL, relaxed);

	for (uint32_t i = 0; buf != NULL && i < nb->per_thread; i++) {
		int e;

		seed = seed * 6364136223846793005ULL + 1442695040888963407ULL;
		e = ufs_read_native(nb->part, (seed >> 20) % (nb->span / nb->size) * nb->size, buf, nb->size);
		if (e != 0) {
			nb->error = e;
		}
	}
	if (buf != NULL) {
		kfree_data(buf, nb->size);
	}
	lck_mtx_lock(&ufs_lock);
	nb->left--;
	wakeup(nb);
	lck_mtx_unlock(&ufs_lock);
}

static void
ufs_native_bench(void)
{
	static const uint32_t sizes[] = { 4096, 32768, 131072, 524288 };
	static const uint32_t threads[] = { 1, 2, 4, 8, 16, 31 };
	uint32_t part = ufs_entry("darwin");

	if (part >= BLOCK_MAX_PARTS || ufs_lun[part] == 0xff) {
		printf("ufs: native bench: no darwin\n");
		return;
	}
	for (unsigned z = 0; z < sizeof(sizes) / sizeof(sizes[0]); z++) {
		for (unsigned t = 0; t < sizeof(threads) / sizeof(threads[0]); t++) {
			struct ufs_nb nb = {
				.part = part, .size = sizes[z], .span = ufs_part_bytes(part),
				.per_thread = (sizes[z] <= 32768 ? 8192 : 2048) / threads[t] + 1, .seed = 12345 + z * 100 + t,
			};
			uint64_t started = mach_absolute_time(), ns, bytes;

			nb.left = threads[t];
			for (uint32_t i = 0; i < threads[t]; i++) {
				thread_t th;

				if (kernel_thread_start(ufs_nb_thread, &nb, &th) == KERN_SUCCESS) {
					thread_deallocate(th);
				} else {
					lck_mtx_lock(&ufs_lock);
					nb.left--;
					lck_mtx_unlock(&ufs_lock);
				}
			}
			lck_mtx_lock(&ufs_lock);
			while (nb.left > 0) {
				msleep(&nb, &ufs_lock, PRIBIO, "ufsbench", NULL);
			}
			lck_mtx_unlock(&ufs_lock);
			absolutetime_to_nanoseconds(mach_absolute_time() - started, &ns);
			bytes = (uint64_t)nb.per_thread * threads[t] * sizes[z];
			printf("ufs: native bench: %6u bytes, %2u in flight: %4llu MB/s, %6llu reads/s, %5llu us a read%s\n",
			    sizes[z], threads[t], ns ? bytes * 1000 / ns : 0, ns ? (bytes / sizes[z]) * 1000000000ULL / ns : 0,
			    ns / 1000 * threads[t] / (bytes / sizes[z]), nb.error ? " (ERRORS)" : "");
		}
	}
	ufshc_report("after the bench");
}

/* kern.hakios.ufs_native: 1 while reads go through this kernel's own driver; 0 or 1 may be set */
static int
ufs_sysctl_native(__unused struct sysctl_oid *oidp, __unused void *arg1, __unused int arg2, struct sysctl_req *req)
{
	int value = ufs_native_on, error, changed = 0;

	error = sysctl_io_number(req, value, sizeof(value), &value, &changed);
	if (error != 0 || !changed) {
		return error;
	}
	if (ufs_own_on) {
		return value != 0 ? 0 : EPERM;  /* (core8, ufs_own=1: there is no loader to read through) */
	}
	if (value != 0) {
		if (!(ufs_native_mapped && ufshc_available()) || ufs_native_in(true) != 0) {
			return ENXIO;
		}
		ufs_native_on = true;
	} else {
		ufs_native_on = false;
		ufs_native_out("kern.hakios.ufs_native=0");
	}
	return 0;
}
SYSCTL_PROC(_kern_hakios, OID_AUTO, ufs_native, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, NULL, 0,
    ufs_sysctl_native, "I", "1: the phone's storage is read by this kernel's own UFS driver, 0: through the loader");
SYSCTL_QUAD(_kern_hakios, OID_AUTO, ufs_native_fallbacks, CTLFLAG_RD | CTLFLAG_LOCKED, &ufs_native_fallbacks,
    "times a read of this kernel's own UFS driver failed and the loader's was used instead");

/* ---- bringing it up ---- */

void
hakios_ufs_init(void)
{
	uint64_t pa = 0, buffer_pa;
	uint32_t check = 0, made = 0;
	vm_offset_t base;

	if (!PE_parse_boot_argn("ufs_shared_pa", &pa, sizeof(pa)) || pa == 0) {
		return;                 /* the loader was not asked for ufs=2: there is nothing to read through */
	}
	base = ml_io_map_unmappable((vm_offset_t)(pa & ~(UFS_PAGE - 1)),
	    ((pa & (UFS_PAGE - 1)) + sizeof(struct loader_block) + UFS_PAGE - 1) & ~(UFS_PAGE - 1), VM_WIMG_WCOMB);
	ufs_page = (volatile struct loader_block *)(base + (pa & (UFS_PAGE - 1)));
	if (ufs_page->magic != BLOCK_MAGIC || ufs_page->version != BLOCK_VERSION ||
	    ufs_page->size != sizeof(struct loader_block) || ufs_page->parts > BLOCK_MAX_PARTS) {
		printf("ufs: the loader's page at %llx is not one this kernel knows (magic %llx, version %u, size %u)\n",
		    pa, ufs_page->magic, ufs_page->version, ufs_page->size);
		return;
	}
	if (ufs_page_wrong() != NULL) {
		printf("ufs: the loader's page at %llx is not used: %s\n", pa, ufs_page_wrong());
		return;
	}
	ufs_parts = ufs_page->parts;
	ufs_buffer_size = ufs_page->buffer_size;
	buffer_pa = ufs_page->buffer_pa;
	ufs_buffer = (uint8_t *)(ml_io_map_unmappable((vm_offset_t)(buffer_pa & ~(UFS_PAGE - 1)),
	    ((buffer_pa & (UFS_PAGE - 1)) + ufs_buffer_size + UFS_PAGE - 1) & ~(UFS_PAGE - 1), VM_WIMG_DEFAULT) +
	    (buffer_pa & (UFS_PAGE - 1)));
	ufs_seq = ufs_page->answer.answered;      /* a loader that served an earlier kernel counts on from there */

	ufs_bmajor = bdevsw_add(-1, &ufs_bdevsw);
	ufs_cmajor = ufs_bmajor < 0 ? -1 : cdevsw_add_with_bdev(-1, &ufs_cdevsw, ufs_bmajor);
	if (ufs_cmajor < 0) {
		printf("ufs: no device numbers to be had\n");
		return;
	}
	for (uint32_t i = 0; i < ufs_parts; i++) {
		char name[48];

		ufs_bsize[i] = ufs_page->part[i].block_size;
		if (ufs_page->part[i].flags & BLOCK_PART_UNIT) {
			continue;               /* the units are for this kernel's own driver to be checked against */
		}
		snprintf(name, sizeof(name), "ufs_%s", ufs_page->part[i].name);
		if (devfs_make_node(makedev(ufs_bmajor, i), DEVFS_BLOCK, UID_ROOT, GID_OPERATOR, 0640, "%s", name) == NULL) {
			printf("ufs: no node for %s (the same name twice?)\n", name);
			continue;
		}
		snprintf(name, sizeof(name), "rufs_%s", ufs_page->part[i].name);
		(void)devfs_make_node(makedev(ufs_cmajor, i), DEVFS_CHAR, UID_ROOT, GID_OPERATOR, 0640, "%s", name);
		made++;
	}
	ufs_ready = true;
	printf("ufs: %u partitions of the phone's storage as /dev/ufs_NAME and /dev/rufs_NAME, read only, "
	    "through the loader's page at %llx and its %u KB buffer\n", made, pa, ufs_buffer_size >> 10);
	ufs_workers_start();

	/*
	 * ufs_write=1: /dev/rufs_darwin takes writes, past the Darwin volume and the cryptexes. darwin
	 * has to be the partition the port was set up with, in everything the loader's table says of
	 * it; the loader looks at its GUIDs besides, and refuses the same bounds of its own accord.
	 */
	check = 0;
	if (PE_parse_boot_argn("ufs_write", &check, sizeof(check)) && check == 1) {
		uint32_t offered = ufs_page->write_part_plus_one;

		/*
		 * (popsicle) no partition of the port's own: darwin is the DSU image in HyperOS's userdata, written through its
		 * extents by the loader from its write_first on (loader { dsu-darwin }: past the system image). The loader
		 * keeps the bound itself; here it is only checked to be one.
		 */
		if (offered != 0 && offered <= ufs_parts && (ufs_page->part[offered - 1].flags & BLOCK_PART_DSU) &&
		    strncmp((const char *)ufs_page->part[offered - 1].name, "darwin", 7) == 0 &&
		    ufs_page->part[offered - 1].block_size == 4096 && ufs_page->write_first >= 262144 &&
		    ufs_page->write_first < ufs_page->part[offered - 1].blocks) {
			ufs_write_part = (int)(offered - 1);
			ufs_write_first = ufs_page->write_first;
			offered = 0;            /* (the checks below are of a partition of the port's own) */
		} else if (!UFS_OWN) {
			printf("ufs: nothing takes writes: this board's file does not say which partition is the port's own (storage { })\n");
			offered = 0;
		} else if (offered == 0 || offered > ufs_parts || ufs_page->write_first != UFS_WRITE_FIRST) {
			printf("ufs: the loader offers no partition to write into (ufs_write=1 on its command "
			    "line too, and a loader that knows about writes, built with the same board file)\n");
			offered = 0;
		}
		for (uint32_t i = 0; offered != 0 && i < ufs_parts; i++) {
			const char *why = NULL;

			if (strncmp((const char *)ufs_page->part[i].name, "darwin", 7) != 0) {
				continue;
			}
			if (i != offered - 1) {
				why = "the loader offers another partition";
			} else if (ufs_page->part[i].flags & BLOCK_PART_UNIT) {
				why = "it is a whole logical unit, not the partition";
			} else if (ufs_page->part[i].unit != 0) {
				/* the first unit UEFI lists, which this kernel's own driver reads as LUN 0 and
				 * has compared with the loader's reads; the device path this firmware gives
				 * says no logical unit number at all, so part[].lun is 0xff for every unit */
				why = "it is not on the first logical unit";
			} else if (ufs_page->part[i].start_lba != UFS_DARWIN_FIRST) {
				why = "it does not begin where it did";
			} else if (ufs_page->part[i].blocks != UFS_DARWIN_BLOCKS) {
				why = "it is not the size it was";
			} else if (ufs_page->part[i].block_size != 4096) {
				why = "its blocks are not 4096 bytes";
			}
			if (why != NULL) {
				printf("ufs: darwin: no write will be asked for: %s\n", why);
				continue;
			}
			ufs_write_part = (int)i;
			ufs_write_first = UFS_WRITE_FIRST;
		}
		if (ufs_write_part >= 0) {
			printf("ufs: /dev/rufs_darwin takes writes, whole blocks from %llu on (%llu MB of it)%s; "
			    "everything else of the storage is read only\n", ufs_write_first,
			    (ufs_page->part[ufs_write_part].blocks - ufs_write_first) * 4096 >> 20,
			    (ufs_page->part[ufs_write_part].flags & BLOCK_PART_DSU) ? " -- the DSU image" : "");
		} else {
			printf("ufs: nothing takes writes: darwin is not among the partitions\n");
		}
	}

	/*
	 * ufs_native=1: through this kernel's own driver instead, its own transfer list in the
	 * controller for the run, if all is as expected; 2: only look; 3: a dry run -- the list in and
	 * out again, and in once more for the end of the run to take out, no command sent.
	 */
	check = 0;
	memset(ufs_lun, 0xff, sizeof(ufs_lun));
	/*
	 * (core8) c8=BITS: all of it in one short word, for a command line near its limit (about 525 characters): any bit is
	 * ufs_native=1 ufs_hci4=1, and 1 ufs_nw=1 (dry run), 2 ufs_nw=2 (shadow), 4 ufs_nwr=1, 8 ufs_own=1, 16 ufs_klog=1,
	 * 32 ufs_klog=2. The long names, given too, win.
	 */
	{
		uint32_t bits = 0;

		if (PE_parse_boot_argn("c8", &bits, sizeof(bits)) && (bits & 63) != 0) {
			ufs_c8 = bits & 63;
			check = 1;
		}
	}
	if (ufs_c8 != 0 || (PE_parse_boot_argn("ufs_native", &check, sizeof(check)) && check != 0)) {
		if (ufs_c8 != 0) {
			PE_parse_boot_argn("ufs_native", &check, sizeof(check));
			if (check == 0) {
				check = 1;
			}
		}
		struct ufshc_loader offer = {
			.hc_pa = ufs_page->native.hc_pa, .area_pa = ufs_page->native.area_pa,
			.area_size = ufs_page->native.area_size, .ucd_offset = ufs_page->native.ucd_offset,
			.ucd_size = ufs_page->native.ucd_size, .slots = ufs_page->native.slots,
			.uefi_lo = ufs_page->native.uefi_utrlba, .uefi_hi = ufs_page->native.uefi_utrlbau,
			.take_back = &ufs_page->loader_native.take_back, .list_in = &ufs_page->kernel_native.list_in,
			.switched_in = (uint32_t *)&ufs_page->kernel_native.switched_in,
			.switched_out = (uint32_t *)&ufs_page->kernel_native.switched_out,
			.cnr_at_switch = &ufs_page->kernel_native.cnr_at_switch,
		};
		uint32_t mode = check, compare = 0;

		PE_parse_boot_argn("ufs_native_check", &compare, sizeof(compare));
		PE_parse_boot_argn("ufs_hci4", &ufs_hci4, sizeof(ufs_hci4));            /* (core8: see above) */
		PE_parse_boot_argn("ufs_hci4_wait", &ufs_hci4_wait, sizeof(ufs_hci4_wait));
		if (ufs_hci4_wait > 120) {
			ufs_hci4_wait = 120;
		}
		/* (core8 stage 2: see ufs_nw above; all of it on a 4.x host's stage 1 only) */
		if (ufs_c8 != 0 && !PE_parse_boot_argn("ufs_hci4", &ufs_hci4, sizeof(ufs_hci4))) {
			ufs_hci4 = 1;
		}
		if (ufs_hci4) {
			uint32_t cpus = 0, poller = 2;

			ufs_nw = (ufs_c8 & 2) ? 2 : (ufs_c8 & 1) ? 1 : 0;
			ufs_nwr = (ufs_c8 & 4) ? 1 : 0;
			ufs_own = (ufs_c8 & 8) ? 1 : 0;
			ufs_klog = (ufs_c8 & 16) ? 1 : (ufs_c8 & 32) ? 2 : 0;
			PE_parse_boot_argn("ufs_nw", &ufs_nw, sizeof(ufs_nw));
			PE_parse_boot_argn("ufs_nwr", &ufs_nwr, sizeof(ufs_nwr));
			PE_parse_boot_argn("ufs_own", &ufs_own, sizeof(ufs_own));
			PE_parse_boot_argn("ufs_klog", &ufs_klog, sizeof(ufs_klog));
			PE_parse_boot_argn("ufs_klog_secs", &ufs_klog_secs, sizeof(ufs_klog_secs));
			if (ufs_klog_secs < 1 || ufs_klog_secs > 600) {
				ufs_klog_secs = 5;
			}
			/* someone serves the mailbox (the loader's core), unless every core is this kernel's (cpus=8); ufs_poller=0/1 says */
			if (PE_parse_boot_argn("cpus", &cpus, sizeof(cpus)) && cpus >= 8) {
				ufs_poller = false;
			}
			if (PE_parse_boot_argn("ufs_poller", &poller, sizeof(poller)) && poller <= 1) {
				ufs_poller = poller == 1;
			}
			if (ufs_nwr != 0) {
				ufs_nwr = 1;
			}
		}
		offer.nudge = ufs_hci4 && ufs_poller ? ufs_nudge : NULL;        /* (core8: only if someone answers) */
		if (!ufshc_probe(&offer, mode == 2)) {
			if (mode != 2) {
				ufs_say("ufs: this kernel's own UFS driver is not used: through the loader\n");
			}
			if (ufs_own && !ufs_poller) {
				/* (core8) nobody serves the mailbox: no run without storage -- back to the loader, saying why */
				printf("ufs: own: REFUSED: this kernel's own driver could not be used and nobody serves the loader's mailbox "
				    "(cpus=8): back to the loader\n");
				loader_return();
			}
		} else if (ufs_hci4 && ufs_own && mode == 1) {
			const char *why = NULL;

			if (compare != 0) {
				why = "ufs_native_check compares with the loader's reads, which ufs_own=1 has none of";
			} else if (!ufs_own_start(&why)) {
				/* (why says) */
			}
			if (why == NULL) {
				ufs_native_mapped = true;
				ufs_native_on = true;
				ufs_own_on = true;
				ufs_stage2_setup();
				ufshc_own(true);
				printf("ufs: own: the controller is this kernel's for the run: the units told by their GPTs, the DSU image by "
				    "its metadata, all read natively; nothing asked of the loader from here on; writes %s\n", ufs_nwr_on ?
				    "native, to the store's windows only" : "refused (ufs_nwr=1 for native ones)");
			} else if (ufs_poller) {
				printf("ufs: own: not taken: %s; through the loader (someone serves it)\n", why);
			} else {
				printf("ufs: own: REFUSED: %s, and nobody serves the loader's mailbox (cpus=8): back to the loader\n", why);
				loader_return();
			}
		} else if (mode == 3) {
			printf("ufs: native: dry run: this kernel's list in and out, no command\n");
			if (ufs_native_in(false) == 0) {
				IOSleep(1000);
				ufs_native_out("dry run");
				IOSleep(500);
				ufs_native_in(false);
				printf("ufs: native: dry run: the list stays in for the end of the run\n");
			}
		} else if (ufs_hci4 && !ufs_dsu_find(ufs_read_mailbox)) {
			ufs_say("ufs: this kernel's own UFS driver is not used (ufs_hci4=1: the DSU image would have no way): through the loader\n");
		} else if (ufs_native_map_all()) {
			ufs_native_mapped = true;
			if (compare != 0) {
				/* right here, in bsd_init's thread, and then back to the loader */
				ufs_native_check();
				hakios_ufs_report("after the check");
				loader_return();
			}
			ufs_native_on = true;
			compare = 0;
			if (PE_parse_boot_argn("ufs_native_bench", &compare, sizeof(compare)) && compare != 0) {
				ufs_native_bench();
				hakios_ufs_report("after the bench");
				loader_return();
			}
			ufs_say("ufs: the partitions (LUN 0-%u) are read by this kernel's own UFS driver, its list in the "
			    "controller (kern.hakios.ufs_native=0: through the loader)\n", ufs_native_luns - 1);
			if (ufs_hci4) {
				ufs_stage2_setup();     /* (core8 stage 2) */
			}
		} else {
			ufs_say("ufs: this kernel's own UFS driver is not used: through the loader\n");
		}
		if (compare != 0 && !ufs_native_mapped) {
			/*
			 * (core8, 2026-12-18) a check boot whose check cannot run: back to the loader now, the reason above -- not on into
			 * a boot made for the check (no writes: tzinit's EROFS, a panic)
			 */
			printf("ufs: ufs_native_check=1: the check did not run (this kernel's own driver not used, the reason above): "
			    "back to the loader\n");
			hakios_ufs_report("the check not run");
			loader_return();
		}
	}

	if (PE_parse_boot_argn("ufs_bench", &check, sizeof(check)) && check != 0) {
		/* right here, in bsd_init's thread, and then back to the loader: nothing else is wanted */
		ufs_bench(NULL, THREAD_AWAKENED);
		loader_return();
	}
	check = 0;
	if (PE_parse_boot_argn("ufs_check", &check, sizeof(check)) && check == 2) {
		/* right here, whichever way the partitions are read (ufs_native=), and back to the loader */
		ufs_check((void *)1, THREAD_AWAKENED);
		hakios_ufs_report("after the check");
		loader_return();
	}
	if (check == 1) {
		thread_t thread;

		if (kernel_thread_start(ufs_check, NULL, &thread) == KERN_SUCCESS) {
			thread_deallocate(thread);
		}
	}
}

/*
 * The run is ending (loader_return, before the other processors are stopped): nothing more is asked
 * of the loader, and a request it has not answered yet is waited for (2 s at most), so that the loader
 * is never in the middle of a read of the storage while this kernel takes the processors and the
 * interrupt controller away -- which, with the system volume read from the storage (DSU=2), it was.
 */
void
hakios_ufs_close(void)
{
	uint64_t deadline;

	if (ufs_page == NULL) {
		return;
	}
	ufs_closing = true;
	ufs_barrier();
	clock_interval_to_deadline(2, NSEC_PER_SEC, &deadline);
	/* (and one that is being raised: it sees ufs_closing and is not, or is raised and answered -- ufs_request) */
	while ((ufs_asking || ufs_page->answer.answered != ufs_page->ask.request) && mach_absolute_time() < deadline) {
		__builtin_arm_yield();
	}
}
