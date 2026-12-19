/*
 * The storage's driver itself (drivers/board/ufs.c), run as a host program: the one
 * place of the kernel from which a write can reach a phone's flash. It asks the loader, which stays on
 * core 0 with UEFI's driver, through a page of memory and a buffer. So the model here is that loader: a
 * thread that answers what the page asks, over a made-up disk, and that notes every request -- above all
 * every write, with whether it is one the port may make: into its own partition, past what the build
 * puts there. The loader on a phone refuses the others of its own accord (arch/arm64/boot/src/own_partition.c,
 * workbench/loader_own_partition_test.c); this test is that the kernel never asks for one.
 *
 *   ufs_driver_test SCENARIO      one scenario a process: the driver keeps its state in statics
 */
#include <unistd.h>

#include "fakekernel.h"

extern char log_text[];
void loader_log_putc(char c);

/* what the driver says, kept where logged() looks */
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

/* (the kernel's printf takes %llu for a uint64_t, which on this host is an unsigned long of the same size) */
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wformat"
#pragma GCC diagnostic ignored "-Wsign-compare"
#pragma GCC diagnostic ignored "-Wunused-variable"
#define printf said
#include "board/board.c"
#include "board/ufs.c"
#undef printf                           /* (the driver's is its own: what the test prints is the test's) */
#pragma GCC diagnostic pop

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)

/* ---- the loader: its page, its buffer, the disk behind it ----------------------------------------- */

#define PAGE_PA         0x9f704080ull           /* (not at the start of its page, as the loader's is not) */
#define BUFFER_PA       0x9f800000ull
#define BUFFER          0x10000u                /* 64 KiB: sixteen of darwin's blocks a request */
#define MAP_PAGE        0x4000ul

/* the partitions, as the loader's table has them */
enum { BOOT, UNIT0, DARWIN, SUPER, PARTS };
/* the board's storage { } (workbench/devices/phone-video): darwin's place on its unit and where writing begins */
#define DARWIN_FIRST    25374720ull
#define DARWIN_BLOCKS   5242875ull
#define WRITE_FIRST     2042368ull

static _Alignas(16384) uint8_t page_memory[2 * MAP_PAGE + sizeof(struct loader_block)];
static struct loader_block *const page = (struct loader_block *)(void *)(page_memory + (PAGE_PA & (MAP_PAGE - 1)));
static _Alignas(16384) uint8_t buffer[BUFFER];
static unsigned mapped_elsewhere;

vm_offset_t
ml_io_map_unmappable(vm_offset_t phys, vm_size_t size __unused, unsigned int flags __unused)
{
	if (phys == (PAGE_PA & ~(MAP_PAGE - 1))) {
		return (vm_offset_t)page_memory;
	}
	if (phys == BUFFER_PA) {
		return (vm_offset_t)buffer;
	}
	mapped_elsewhere++;
	fprintf(stderr, "MODEL: %#lx mapped, which is neither the loader's page nor its buffer\n", (unsigned long)phys);
	return (vm_offset_t)buffer;
}

/* The disk: every byte of every partition is a function of where it is, until it is written. */
static uint8_t
made_up(uint32_t part, uint64_t offset)
{
	return (uint8_t)((offset >> 12) * 31 + (offset >> 9) * 7 + offset + part * 101);
}

#define KEPT            96                      /* blocks that were written, as they were written */
static struct { uint32_t part; uint64_t lba; uint8_t data[4096]; } kept[KEPT];
static unsigned kept_n;

static const uint8_t *
written(uint32_t part, uint64_t lba)
{
	for (unsigned i = kept_n; i-- > 0;) {
		if (kept[i].part == part && kept[i].lba == lba) {
			return kept[i].data;
		}
	}
	return NULL;
}

/* what was asked of the loader, in order */
#define ASKED           256
static struct { uint32_t op, part; uint64_t lba, count; } asked[ASKED];
static volatile unsigned asked_n;
static volatile unsigned writes_asked, wrong_writes, too_long;
static volatile int64_t answer_status;         /* what the loader answers instead of serving (0: it serves) */
static volatile bool silent;                   /* the loader has stopped answering */
static volatile bool list_in;                  /* this kernel's own transfer list is in the controller */
static unsigned flushes;

/* A write the port may make: into darwin, from the block past what the build puts there, inside the partition. */
static uint32_t dsu_write_part = ~0u;           /* (core8 stage 2) the DSU image, when it is darwin and takes writes */
static bool
allowed(uint32_t part, uint64_t lba, uint64_t count)
{
	if (part == dsu_write_part) {
		return lba >= page->write_first && count <= page->part[part].blocks && lba <= page->part[part].blocks - count;
	}
	return part == DARWIN && lba >= WRITE_FIRST && count <= DARWIN_BLOCKS && lba <= DARWIN_BLOCKS - count;
}

/*
 * (core8) A phone whose system image is a DSU image (popsicle): three more entries in the loader's table -- metadata, with
 * Android's lp_metadata in it, userdata, and the image itself, whose blocks are where its extents in userdata put them.
 * Only the dsu_ scenarios list them (page->parts); the loader's answers for the image go through the same extents.
 */
enum { METADATA = PARTS, USERDATA, DSU_IMAGE, PARTS_DSU };
#define USERDATA_ON_ITS_UNIT    0x2000000ull    /* where userdata begins on its unit, in bytes */
#define USERDATA_BLOCKS         (1ull << 20)    /* 4 GiB (made up: nothing of it is kept but what is written) */
#define META_BLOCKS             64
static uint8_t meta_image[META_BLOCKS * 4096];
static struct { uint64_t sector, count; } dsu_model[8] = {
	{ 409600, 8192 }, { 8, 2048 }, { 200000, 16 }, { 300000, 4096 },   /* 4 MiB, 1 MiB, 8 KiB, 2 MiB: out of order on purpose */
};
static unsigned dsu_model_n = 4;
static uint64_t
dsu_model_bytes(void)
{
	uint64_t total = 0;

	for (unsigned x = 0; x < dsu_model_n; x++) {
		total += dsu_model[x].count * 512;
	}
	return total;
}

/* byte `at` of the image: the userdata byte its extent puts there */
static uint8_t
dsu_byte(uint64_t at)
{
	for (unsigned x = 0; x < dsu_model_n; x++) {
		if (at < dsu_model[x].count * 512) {
			return made_up(USERDATA, dsu_model[x].sector * 512 + at);
		}
		at -= dsu_model[x].count * 512;
	}
	return 0xee;                            /* (past the image) */
}

/*
 * (core8 stage 2) The unit userdata is on, as both ways see it -- the loader's (its writes into the DSU image go through
 * the extents, as the loader's dsu_write does) and this kernel's own (ufshc_read/ufshc_write below): blocks written are
 * kept by their place on the unit; the rest is made up (userdata), the metadata image, a GPT (own), or zero (boot_b).
 */
#define OVER            8192
static struct over { uint64_t block; uint8_t data[4096]; } *over;
static unsigned over_n;
static volatile bool loader_writes_wrong, native_writes_wrong;
static bool s2_model;                           /* (core8 stage 2) the unit's GPT, metadata, userdata, boot_b: one model both ways */
static uint8_t gpt_image[8 * 4096];            /* blocks 0..7 of the unit, for ufs_own=1: its GPT */
#define META_ON_ITS_UNIT        (1000ull * 4096)
#define BOOTB_FIRST             1100000ull     /* boot_b's first block on the unit (past userdata) */
#define BOOTB_BLOCKS            24576ull       /* 96 MiB */

static struct over *
over_find(uint64_t block)
{
	for (unsigned i = over_n; i-- > 0;) {
		if (over[i].block == block) {
			return &over[i];
		}
	}
	return NULL;
}

static void
over_put(uint64_t block, const uint8_t *d, bool wrong)
{
	struct over *o = over_find(block);

	if (over == NULL) {
		over = calloc(OVER, sizeof(*over));
	}
	if (o == NULL) {
		if (over_n == OVER) {
			fprintf(stderr, "MODEL: more blocks written than kept\n");
			return;
		}
		o = &over[over_n++];
		o->block = block;
	}
	memcpy(o->data, d, 4096);
	if (wrong) {
		o->data[123] ^= 0x40;
	}
}

/* bytes [off, off + len) of the unit: false if that is not a place the model has */
static bool
unit_read(uint64_t off, uint8_t *dst, uint64_t len)
{
	for (uint64_t i = 0; i < len;) {
		uint64_t at = off + i, block = at / 4096, in = at % 4096, n = 4096 - in < len - i ? 4096 - in : len - i;
		const struct over *o = over_find(block);

		if (o != NULL) {
			memcpy(dst + i, o->data + in, n);
		} else if (at + n <= sizeof(gpt_image)) {
			memcpy(dst + i, gpt_image + at, n);
		} else if (at >= META_ON_ITS_UNIT && at + n <= META_ON_ITS_UNIT + sizeof(meta_image)) {
			memcpy(dst + i, meta_image + (at - META_ON_ITS_UNIT), n);
		} else if (at >= USERDATA_ON_ITS_UNIT && at + n <= USERDATA_ON_ITS_UNIT + USERDATA_BLOCKS * 4096) {
			for (uint64_t b = 0; b < n; b++) {
				dst[i + b] = made_up(USERDATA, at - USERDATA_ON_ITS_UNIT + b);
			}
		} else if (at >= BOOTB_FIRST * 4096 && at + n <= (BOOTB_FIRST + BOOTB_BLOCKS) * 4096) {
			memset(dst + i, 0, n);
		} else {
			return false;
		}
		i += n;
	}
	return true;
}

/* byte `at` of the DSU image: where on the unit its extent puts it (~0: past the image) */
static uint64_t
image_to_unit(uint64_t at)
{
	for (unsigned x = 0; x < dsu_model_n; x++) {
		if (at < dsu_model[x].count * 512) {
			return USERDATA_ON_ITS_UNIT + dsu_model[x].sector * 512 + at;
		}
		at -= dsu_model[x].count * 512;
	}
	return ~0ull;
}

static bool
image_read(uint64_t at, uint8_t *dst, uint64_t len)
{
	for (uint64_t i = 0; i < len; i += 4096) {
		uint64_t u = image_to_unit(at + i);

		if (u == ~0ull || u % 4096 != 0 || !unit_read(u, dst + i, 4096)) {
			return false;
		}
	}
	return true;
}

static uint8_t
model_byte(uint32_t part, uint64_t offset)
{
	if (part == METADATA) {
		return offset < sizeof(meta_image) ? meta_image[offset] : 0;
	}
	if (part == DSU_IMAGE) {
		return dsu_byte(offset);
	}
	return made_up(part, offset);
}

static void
serve(void)
{
	uint32_t op = page->ask.op, part = page->ask.part;
	uint64_t lba = page->ask.lba, count = page->ask.count, size;

	if (asked_n < ASKED) {
		asked[asked_n].op = op;
		asked[asked_n].part = part;
		asked[asked_n].lba = lba;
		asked[asked_n].count = count;
	}
	asked_n++;
	page->answer.status = 0;
	if (part >= page->parts || count == 0 || count > BUFFER / page->part[part].block_size) {
		too_long++;
		page->answer.status = (int64_t)0x8000000000000002ull;   /* (EFI_INVALID_PARAMETER) */
		return;
	}
	size = page->part[part].block_size;
	if (op == BLOCK_OP_WRITE) {
		writes_asked++;
		if (!allowed(part, lba, count)) {
			wrong_writes++;
			page->answer.status = (int64_t)0x8000000000000008ull;   /* (EFI_WRITE_PROTECTED: the loader's own refusal) */
			return;
		}
	}
	if (answer_status != 0) {
		page->answer.status = answer_status;
		return;
	}
	if (s2_model && (page->part[part].flags & BLOCK_PART_UNIT) && op == BLOCK_OP_READ) {
		/* (core8 stage 2) the whole unit, as this kernel's own driver reads it too */
		if (!unit_read(lba * size, buffer, count * size)) {
			page->answer.status = (int64_t)0x8000000000000002ull;
		}
		return;
	}
	if (part == dsu_write_part) {
		/* (core8 stage 2) the image as the loader has it: through the extents, onto the unit both ways see */
		for (uint64_t i = 0; i < count; i++) {
			uint64_t u = image_to_unit((lba + i) * 4096);

			if (op == BLOCK_OP_WRITE) {
				over_put(u / 4096, buffer + i * 4096, loader_writes_wrong);
			} else if (!unit_read(u, buffer + i * 4096, 4096)) {
				page->answer.status = (int64_t)0x8000000000000002ull;
			}
		}
		return;
	}
	for (uint64_t i = 0; i < count; i++) {
		if (op == BLOCK_OP_WRITE) {
			if (kept_n < KEPT) {
				kept[kept_n].part = part;
				kept[kept_n].lba = lba + i;
				memcpy(kept[kept_n].data, buffer + i * size, size);
				kept_n++;
			}
		} else if (written(part, lba + i) != NULL) {
			memcpy(buffer + i * size, written(part, lba + i), size);
		} else {
			for (uint64_t b = 0; b < size; b++) {
				buffer[i * size + b] = model_byte(part, (lba + i) * size + b);
			}
		}
	}
}

/* core 0: it looks at the page, serves what is asked and says so */
static void *
core0(void *unused __unused)
{
	for (;;) {
		uint32_t request;

		__sync_synchronize();
		request = page->ask.request;
		if (silent || request == page->answer.answered) {
			usleep(20);
			continue;
		}
		serve();
		__sync_synchronize();
		page->answer.answered = request;
		__sync_synchronize();
	}
	return NULL;
}

static void (*while_flushing)(void);           /* (what happens elsewhere meanwhile, once: a write's bytes leaving the cache) */
void
FlushPoC_DcacheRegion(vm_offset_t va __unused, size_t length __unused)
{
	void (*then)(void) = while_flushing;

	flushes++;
	while_flushing = NULL;
	if (then != NULL) {
		then();
	}
}
static unsigned loader_returns;
void loader_return(void) { loader_returns++; }
/* (core8) what ufs.c calls now that the test had no stand-in for (mpss.c's TrustZone lock, ramfs_flash.h's commit) */
void hakios_scm_serialize(bool enter __unused) {}
void hakios_ramfs_flash_commit(const char *why __unused) {}

/*
 * this kernel's own driver of the controller (board/ufshc.c) is not part of this: it is there, and not used -- but by
 * the scenarios of the way between the two, which say what its reads answer (darwin's bytes, from where its unit has
 * it) and whether its list goes back in
 */
static unsigned switched_out, switched_in, native_reads;
static int native_error = EIO, switch_in_error = EIO;
static bool probe_ok;                           /* (core8 stage 2) the stand-in's probe takes the controller */
static bool nudge_given;
bool ufshc_probe(const struct ufshc_loader *loader, bool only __unused) { nudge_given = loader->nudge != NULL; return probe_ok; }
bool ufshc_available(void) { return probe_ok; }
void ufshc_set_luns(uint32_t mask __unused) {}
static void (*while_switching_in)(void);       /* (what happens elsewhere while the list goes in, with the mailbox held) */
static bool own_held;
int ufshc_switch_in(bool prove __unused) { switched_in++; if (while_switching_in != NULL) { while_switching_in(); } if (switch_in_error == 0 && probe_ok) { list_in = true; } return switch_in_error; }
int ufshc_switch_out(const char *why __unused) { if (own_held) { return EPERM; } switched_out++; if (probe_ok) { list_in = false; } return 0; }
bool ufshc_list_in(void) { return list_in; }

/*
 * (core8 stage 2) its writes: windows set once, writes turned on, every native write and flush noted -- and refused, as
 * the driver does, outside the windows (board/ufshc.c's own refusals are ufs_native_write_test's; here, what ufs.c asks)
 */
#define NATIVE_KEPT     512
static struct ufshc_window *win;
static uint32_t win_n;
static bool win_sealed, writes_on;
static struct { uint8_t lun; uint64_t lba, blocks; } native_w[NATIVE_KEPT];
static unsigned native_w_n, native_w_outside, native_syncs;
static bool
in_windows(const struct ufshc_window *w, uint32_t n, uint8_t lun, uint64_t lba, uint64_t blocks)
{
	for (uint32_t i = 0; i < n; i++) {
		if (w[i].lun == lun && lba >= w[i].first && blocks <= w[i].blocks && lba - w[i].first <= w[i].blocks - blocks) {
			return true;
		}
	}
	return false;
}
static int
window_order(const void *a, const void *b)
{
	const struct ufshc_window *x = a, *y = b;

	return x->lun != y->lun ? (x->lun < y->lun ? -1 : 1) : x->first < y->first ? -1 : x->first > y->first ? 1 : 0;
}
const char *
ufshc_windows_check(struct ufshc_window *w, uint32_t n)
{
	if (n == 0) {
		return "none";
	}
	qsort(w, n, sizeof(*w), window_order);
	for (uint32_t i = 0; i < n; i++) {
		if (w[i].blocks == 0 || (i > 0 && w[i].lun == w[i - 1].lun && w[i - 1].first + w[i - 1].blocks > w[i].first)) {
			return "two windows overlap, or one has no blocks";
		}
	}
	return NULL;
}
int
ufshc_windows_set(const struct ufshc_window *w, uint32_t n)
{
	if (win_sealed) {
		return EBUSY;
	}
	win = calloc(n, sizeof(*win));
	memcpy(win, w, n * sizeof(*win));
	if (ufshc_windows_check(win, n) != NULL) {
		return EINVAL;
	}
	win_n = n;
	win_sealed = true;
	return 0;
}
void ufshc_writes_enable(bool on) { writes_on = on && win_sealed; }
int
ufshc_write_check(const struct ufshc_window *w, uint32_t n, uint8_t lun, uint64_t lba, uint64_t blocks)
{
	return blocks != 0 && in_windows(w, n, lun, lba, blocks) ? 0 : EPERM;
}
int
ufshc_write(uint8_t lun, uint64_t lba, const uint8_t *src, uint64_t blocks)
{
	if (!list_in) {
		return ENXIO;
	}
	if (native_w_n < NATIVE_KEPT) {
		native_w[native_w_n].lun = lun;
		native_w[native_w_n].lba = lba;
		native_w[native_w_n].blocks = blocks;
	}
	native_w_n++;
	if (!writes_on || !in_windows(win, win_n, lun, lba, blocks)) {
		native_w_outside++;
		return EPERM;
	}
	for (uint64_t i = 0; i < blocks; i++) {
		over_put(lba + i, src + i * 4096, native_writes_wrong);
	}
	return 0;
}
int
ufshc_sync(uint8_t lun __unused)
{
	native_syncs++;
	return list_in && writes_on ? 0 : EPERM;
}
void ufshc_own(bool on) { own_held = on; }
#define DARWIN_ON_ITS_UNIT 0x100000ull         /* (where darwin begins on its unit, as a GPT would say) */
int
ufshc_read(uint8_t lun __unused, uint64_t offset, uint8_t *dst, uint64_t len)
{
	native_reads++;
	if (native_error != 0) {
		return native_error;
	}
	if (page->parts >= PARTS_DSU) {
		/* (core8) the dsu_ scenarios: the unit userdata is on, as the model has it; nothing else is read */
		if (!s2_model ? offset < META_ON_ITS_UNIT || !unit_read(offset, dst, len) : !unit_read(offset, dst, len)) {
			return EINVAL;
		}
		return 0;
	}
	for (uint64_t i = 0; i < len; i++) {
		dst[i] = made_up(2, offset - DARWIN_ON_ITS_UNIT + i);  /* (darwin's, part 2) */
	}
	return 0;
}
void ufshc_report(const char *when __unused) {}

static void
partition(uint32_t index, const char *name, uint32_t block_size, uint64_t blocks, uint64_t start_lba, uint8_t flags)
{
	snprintf(page->part[index].name, sizeof(page->part[index].name), "%s", name);
	page->part[index].block_size = block_size;
	page->part[index].blocks = blocks;
	page->part[index].start_lba = start_lba;
	page->part[index].unit = 0;
	page->part[index].lun = 0xff;
	page->part[index].flags = flags;
}

/* The phone as the loader leaves it for a kernel: its page filled in, core 0 serving it. */
static void
loader(const char *arguments)
{
	static char line[400];
	pthread_t thread;

	board = "phone-video";
	fake_delay_divisor = 1000;              /* the driver gives a silent loader 20 s: tens of milliseconds here */
	memset(page, 0, sizeof(*page));
	page->magic = BLOCK_MAGIC;
	page->version = BLOCK_VERSION;
	page->size = sizeof(*page);
	page->parts = PARTS;
	page->buffer_size = BUFFER;
	page->buffer_pa = BUFFER_PA;
	partition(BOOT, "boot", 512, 64, 2048, 0);
	partition(UNIT0, "unit0", 4096, 30617600, 0, BLOCK_PART_UNIT);
	partition(DARWIN, "darwin", 4096, DARWIN_BLOCKS, DARWIN_FIRST, 0);
	partition(SUPER, "super", 4096, 32, 4096, 0);
	page->write_part_plus_one = DARWIN + 1;         /* what a loader started with ufs_write=1 offers */
	page->write_first = WRITE_FIRST;
	page->answer.answered = 40;                     /* (it has served a kernel before this one) */
	page->ask.request = 40;
	snprintf(line, sizeof(line), "ufs_shared_pa=%#llx %s", PAGE_PA, arguments);
	boot_args = line;
	pthread_create(&thread, NULL, core0, NULL);
}

/* the bytes are the disk's own, from that offset of the partition on */
static bool
is_disk(uint32_t part, uint64_t offset, const uint8_t *data, size_t size)
{
	for (size_t i = 0; i < size; i++) {
		if (data[i] != made_up(part, offset + i)) {
			return false;
		}
	}
	return true;
}

static uint64_t n(const char *name) { return get64(name); }
#define AT(block)       ((off_t)((block) * 4096ull))

/* ---- scenarios ------------------------------------------------------------------------------------ */

/* a device numbered one past the last partition (made by hand: the driver makes none) is no device: not opened,
 * no size, nothing asked of it, nothing read through the kernel's own driver */
static void
one_past_the_last(void)
{
	uint32_t size = 0, past;
	uint8_t data[512];

	loader("");
	hakios_ufs_init();
	past = ufs_parts;                       /* (the partitions and the unit the loader lists: the unit is no device) */

	CHECK(ufs_parts >= 3, "the loader's list: %u", ufs_parts);
	CHECK(ufs_open(makedev(ufs_cmajor, past), FREAD, 0, NULL) == ENXIO && ufs_open(makedev(ufs_bmajor, past), FREAD, 0, NULL) == ENXIO,
	    "not opened");
	CHECK(ufs_psize(makedev(ufs_bmajor, past)) == -1 && ufs_psize(makedev(ufs_bmajor, 0)) > 0, "no size");
	CHECK(ufs_ioctl(makedev(ufs_bmajor, past), DKIOCGETBLOCKSIZE, (caddr_t)&size, 0, NULL) == ENXIO, "nothing answered");
	CHECK(ufs_read_native(past, 0, data, sizeof(data)) == ENXIO, "nothing read through the kernel's own driver");
}

/* the partitions become devices, the whole units do not; a disk answers what a program asks of it */
static void
partitions_listed(void)
{
	uint8_t data[4096];
	size_t resid = 9;
	uint32_t size = 0, writable = 9;
	uint64_t count = 0;

	loader("");
	hakios_ufs_init();
	CHECK(logged("ufs: 3 partitions of the phone's storage as /dev/ufs_NAME and /dev/rufs_NAME, read only"), "said: %s", log_text);
	CHECK(fake_disk_open("ufs_boot", FREAD) == 0 && fake_disk_open("ufs_darwin", FREAD) == 0 && fake_disk_open("ufs_super", FREAD) == 0,
	    "the three partitions are block devices");
	CHECK(fake_dev_open("rufs_boot", FREAD) == 0 && fake_dev_open("rufs_darwin", FREAD) == 0, "and character devices");
	CHECK(fake_disk_open("ufs_unit0", FREAD) == -1 && fake_dev_open("rufs_unit0", FREAD) == -1, "a whole unit is no device");
	CHECK(fake_disk_read("ufs_boot", 3, data, 1024, &resid) == 0 && resid == 0 && is_disk(BOOT, 3 * 512, data, 1024), "sectors 3 and 4 of boot");
	CHECK(asked_n == 1 && asked[0].op == BLOCK_OP_READ && asked[0].part == BOOT && asked[0].lba == 3 && asked[0].count == 2,
	    "one request of the loader: blocks %llu, %llu of them", (unsigned long long)asked[0].lba, (unsigned long long)asked[0].count);
	/* what a program asks a disk: darwin is counted in its own blocks until it is told 512 */
	CHECK(fake_disk_ioctl("ufs_darwin", DKIOCGETBLOCKSIZE, &size) == 0 && size == 4096, "blocks of %u", size);
	CHECK(fake_disk_ioctl("ufs_darwin", DKIOCGETBLOCKCOUNT, &count) == 0 && count == DARWIN_BLOCKS, "%llu of them", (unsigned long long)count);
	size = 512;
	CHECK(fake_disk_ioctl("ufs_darwin", DKIOCSETBLOCKSIZE, &size) == 0, "counted in 512");
	CHECK(fake_disk_ioctl("ufs_darwin", DKIOCGETBLOCKCOUNT, &count) == 0 && count == DARWIN_BLOCKS * 8, "then %llu", (unsigned long long)count);
	CHECK(fake_disk_ioctl("ufs_darwin", DKIOCGETPHYSICALBLOCKSIZE, &size) == 0 && size == 4096, "the flash's own blocks stay 4096");
	CHECK(fake_disk_ioctl("ufs_darwin", DKIOCGETMAXBLOCKCOUNTREAD, &count) == 0 && count == BUFFER / 512, "a request is a bufferful at most");
	CHECK(fake_disk_read("ufs_darwin", 8 * 5 + 1, data, 512, &resid) == 0 && is_disk(DARWIN, 5 * 4096 + 512, data, 512), "and a sector is read as one");
	for (uint32_t wrong = 0; wrong < 4; wrong++) {
		static const uint32_t sizes[] = { 256, 8192, 1000, 0 };

		size = sizes[wrong];
		CHECK(fake_disk_ioctl("ufs_darwin", DKIOCSETBLOCKSIZE, &size) == EINVAL, "not counted in %u", size);
	}
	CHECK(fake_disk_ioctl("ufs_darwin", DKIOCISWRITABLE, &writable) == 0 && writable == 0, "the block device is not writable");
	CHECK(fake_disk_ioctl("ufs_darwin", 0x1234, &size) == ENOTTY, "nothing else is answered");
	CHECK(writes_asked == 0 && mapped_elsewhere == 0, "no write was asked for, nothing else was mapped");
}

/* a read is of bytes: from any offset, of any length, over as many of the loader's buffers as it takes */
static void
reads_any_alignment(void)
{
	static uint8_t data[3 * BUFFER];
	size_t done = 0, resid = 0;
	uint64_t end = 32 * 4096;

	loader("");
	hakios_ufs_init();
	CHECK(fake_dev_pread("rufs_darwin", data, 5000, AT(7) + 100, &done) == 0 && done == 5000 && is_disk(DARWIN, 7 * 4096 + 100, data, 5000),
	    "5000 bytes from the middle of block 7");
	CHECK(asked_n == 1 && asked[0].lba == 7 && asked[0].count == 2, "the two blocks that hold them: %llu, %llu",
	    (unsigned long long)asked[0].lba, (unsigned long long)asked[0].count);
	asked_n = 0;
	CHECK(fake_dev_pread("rufs_darwin", data, 2 * BUFFER + 4096, AT(100), &done) == 0 && done == 2 * BUFFER + 4096 &&
	    is_disk(DARWIN, 100 * 4096, data, 2 * BUFFER + 4096), "more than two buffers");
	CHECK(asked_n == 3 && asked[0].count == 16 && asked[1].lba == 116 && asked[1].count == 16 && asked[2].lba == 132 && asked[2].count == 1,
	    "in three requests, none longer than the buffer: %u", asked_n);
	CHECK(too_long == 0, "the loader was never asked for more than its buffer holds");
	/* super is 32 blocks: a read that reaches its end gets what there is */
	CHECK(fake_dev_pread("rufs_super", data, 8192, (off_t)end - 4096 - 10, &done) == 0 && done == 4106 &&
	    is_disk(SUPER, end - 4106, data, 4106), "up to the end: %zu bytes", done);
	CHECK(fake_dev_pread("rufs_super", data, 4096, (off_t)end, &done) == 0 && done == 0, "at the end: none");
	CHECK(fake_dev_pread("rufs_super", data, 4096, -4096, &done) == EINVAL, "before the start: refused");
	asked_n = 0;
	CHECK(fake_disk_read("ufs_super", 31, data, 8192, &resid) == 0 && resid == 4096 && is_disk(SUPER, 31 * 4096, data, 4096),
	    "a block request over the end is cut there: %zu left", resid);
	CHECK(fake_disk_read("ufs_super", 32, data, 4096, &resid) == 0 && resid == 4096, "at the end: nothing, and no error");
	CHECK(fake_disk_read("ufs_super", 33, data, 4096, &resid) == EINVAL, "past it: refused");
	CHECK(asked_n == 1, "and only the first of those three reached the loader: %u", asked_n);
	CHECK(n("ufs_errors") == 0 && n("ufs_requests") == 6, "counted: %llu requests", (unsigned long long)n("ufs_requests"));
}

/* without ufs_write=1 nothing of the storage takes a write, whoever asks and wherever */
static void
read_only_by_default(void)
{
	static uint8_t data[4096];
	size_t done = 9, resid = 0;

	loader("");
	hakios_ufs_init();
	CHECK(try_as_root("var_busy", 1) == 0, "(the writer has said it is the one)");
	CHECK(fake_dev_pwrite("rufs_darwin", data, 4096, AT(WRITE_FIRST), &done) == EROFS && done == 0, "darwin, where a write would go: refused");
	CHECK(fake_dev_pwrite("rufs_boot", data, 512, 0, &done) == EROFS, "boot: refused");
	CHECK(fake_dev_open("rufs_darwin", FREAD | FWRITE) == EROFS && fake_disk_open("ufs_darwin", FREAD | FWRITE) == EROFS, "not opened for writing");
	CHECK(fake_disk_write("ufs_darwin", WRITE_FIRST * 8, data, 4096, &resid) == EROFS, "the block device: refused");
	CHECK(asked_n == 0 && writes_asked == 0, "and the loader was asked nothing: %u", asked_n);
	CHECK(!logged("takes writes"), "nothing is said of writing: %s", log_text);
}

/* with it, the port's own partition takes whole blocks from the block past what the build puts there, and nothing else does */
static void
writes_only_past_the_build(void)
{
	static uint8_t data[3 * 4096], back[3 * 4096];
	size_t done = 9, resid = 0;

	loader("ufs_write=1");
	hakios_ufs_init();
	CHECK(logged("ufs: /dev/rufs_darwin takes writes, whole blocks from 2042368 on"), "said: %s", log_text);
	for (unsigned i = 0; i < sizeof(data); i++) {
		data[i] = (uint8_t)(i * 13 + 5);
	}
	CHECK(try_as_root("var_busy", 1) == 0, "the writer says it is the one");
	CHECK(fake_dev_open("rufs_darwin", FREAD | FWRITE) == 0, "darwin's character device opens for writing");
	/* the first block that may be written, and the two after it */
	CHECK(fake_dev_pwrite("rufs_darwin", data, sizeof(data), AT(WRITE_FIRST), &done) == 0 && done == sizeof(data), "three blocks from the first one allowed");
	CHECK(writes_asked == 1 && asked[0].op == BLOCK_OP_WRITE && asked[0].part == DARWIN && asked[0].lba == WRITE_FIRST && asked[0].count == 3,
	    "one write asked of the loader: blocks %llu, %llu of them", (unsigned long long)asked[0].lba, (unsigned long long)asked[0].count);
	CHECK(kept_n == 3 && memcmp(kept[0].data, data, 4096) == 0 && memcmp(kept[2].data, data + 8192, 4096) == 0, "with the writer's bytes");
	CHECK(flushes >= 1, "which left this core's cache before the loader was asked");
	CHECK(fake_dev_pread("rufs_darwin", back, sizeof(back), AT(WRITE_FIRST), &done) == 0 && memcmp(back, data, sizeof(data)) == 0, "and they read back");
	/* the last block of the partition */
	CHECK(fake_dev_pwrite("rufs_darwin", data, 4096, AT(DARWIN_BLOCKS - 1), &done) == 0 && done == 4096, "the last block");
	/* the block before the first one allowed is the build's: the Darwin volume and the cryptexes */
	CHECK(fake_dev_pwrite("rufs_darwin", data, 4096, AT(WRITE_FIRST - 1), &done) == EROFS && done == 0, "the block before: refused");
	CHECK(fake_dev_pwrite("rufs_darwin", data, 8192, AT(WRITE_FIRST - 1), &done) == EROFS && done == 0, "nor a write that begins there and goes on into what is allowed");
	CHECK(fake_dev_pwrite("rufs_darwin", data, 4096, 0, &done) == EROFS, "the partition's first block: refused");
	/* past the partition's end */
	CHECK(fake_dev_pwrite("rufs_darwin", data, 8192, AT(DARWIN_BLOCKS - 1), &done) == EROFS && done == 0, "over the end: refused whole");
	CHECK(fake_dev_pwrite("rufs_darwin", data, 4096, AT(DARWIN_BLOCKS), &done) == EROFS, "at the end: refused");
	CHECK(fake_dev_pwrite("rufs_darwin", data, 4096, AT(DARWIN_BLOCKS + 100), &done) == EROFS, "past it: refused");
	/* whole blocks only: nothing is read before a write */
	CHECK(fake_dev_pwrite("rufs_darwin", data, 4096, AT(WRITE_FIRST) + 512, &done) == EINVAL, "from the middle of a block: refused");
	CHECK(fake_dev_pwrite("rufs_darwin", data, 1000, AT(WRITE_FIRST), &done) == EINVAL, "part of a block: refused");
	/* every other partition, and darwin's block device */
	CHECK(fake_dev_pwrite("rufs_super", data, 4096, 0, &done) == EROFS && fake_dev_pwrite("rufs_boot", data, 512, 0, &done) == EROFS, "another partition: refused");
	CHECK(fake_dev_open("rufs_super", FREAD | FWRITE) == EROFS, "which does not open for writing either");
	CHECK(fake_disk_write("ufs_darwin", WRITE_FIRST * 8, data, 4096, &resid) == EROFS && fake_disk_open("ufs_darwin", FWRITE) == EROFS,
	    "darwin's block device, where a file system would be: refused");
	CHECK(writes_asked == 2 && wrong_writes == 0, "of all that, the loader was asked for the two writes that are the port's: %u, %u of them wrong",
	    writes_asked, wrong_writes);
	CHECK(n("ufs_writes") == 2 && n("ufs_write_bytes") == 4 * 4096 && n("ufs_write_refused") >= 6 && n("ufs_write_errors") == 0,
	    "counted: %llu writes, %llu bytes, %llu refused here", (unsigned long long)n("ufs_writes"), (unsigned long long)n("ufs_write_bytes"),
	    (unsigned long long)n("ufs_write_refused"));
	CHECK(fake_dev_close("rufs_darwin") == 0, "closed");
}

/* a long write goes a bufferful at a time, and arrives whole */
static void
long_write(void)
{
	static uint8_t data[2 * BUFFER + 8192];
	size_t done = 0;
	bool same = true;

	loader("ufs_write=1");
	hakios_ufs_init();
	for (unsigned i = 0; i < sizeof(data); i++) {
		data[i] = (uint8_t)(i ^ (i >> 11));
	}
	CHECK(try_as_root("var_busy", 1) == 0, "(the writer has said it is the one)");
	CHECK(fake_dev_pwrite("rufs_darwin", data, sizeof(data), AT(WRITE_FIRST + 1000), &done) == 0 && done == sizeof(data), "34 blocks: %zu bytes went", done);
	CHECK(writes_asked == 3 && asked[0].count == 16 && asked[1].lba == WRITE_FIRST + 1016 && asked[1].count == 16 && asked[2].lba == WRITE_FIRST + 1032 &&
	    asked[2].count == 2, "in three requests, none longer than the buffer: %u", writes_asked);
	for (unsigned i = 0; i < 34; i++) {
		same = same && written(DARWIN, WRITE_FIRST + 1000 + i) != NULL && memcmp(written(DARWIN, WRITE_FIRST + 1000 + i), data + i * 4096, 4096) == 0;
	}
	CHECK(same && kept_n == 34, "every block has the writer's bytes: %u blocks", kept_n);
	CHECK(too_long == 0 && wrong_writes == 0, "and nothing else was asked for");
}

/* one writer at a time, and it says so first; a claim left by a process that is gone can be taken */
static void
writer_claims_first(void)
{
	static uint8_t data[4096];
	size_t done = 0;

	loader("ufs_write=1");
	hakios_ufs_init();
	CHECK(fake_dev_pwrite("rufs_darwin", data, 4096, AT(WRITE_FIRST), &done) == EPERM && writes_asked == 0, "without the claim: refused");
	CHECK(try_as_root("var_busy", 7) == EINVAL, "the claim is 1 or 0");
	fake_pid = 200;
	fake_other_pid = 200;
	CHECK(try_as_root("var_busy", 1) == 0 && get("var_busy") == 200, "another process takes it: held by %u", get("var_busy"));
	fake_pid = 100;                 /* this one, while the other is alive */
	CHECK(try_as_root("var_busy", 1) == EBUSY, "then it is not to be had");
	CHECK(try_as_root("var_busy", 0) == EPERM, "nor given back by one that does not hold it");
	CHECK(fake_dev_pwrite("rufs_darwin", data, 4096, AT(WRITE_FIRST), &done) == EPERM && writes_asked == 0, "and a write without it is refused");
	fake_other_pid = 0;             /* the holder was killed */
	CHECK(try_as_root("var_busy", 1) == 0 && get("var_busy") == 100, "left by a process that is gone, it is taken");
	CHECK(logged("var_store: the claim on the store was left by process 200, which is gone"), "and that is said: %s", log_text);
	CHECK(fake_dev_pwrite("rufs_darwin", data, 4096, AT(WRITE_FIRST), &done) == 0 && writes_asked == 1, "and its holder writes");
	CHECK(try_as_root("var_busy", 1) == 0 && get("var_busy") == 100, "taken again by its holder: still its own");
	CHECK(try_as_root("var_busy", 0) == 0 && get("var_busy") == 0, "given back");
	CHECK(fake_dev_pwrite("rufs_darwin", data, 4096, AT(WRITE_FIRST), &done) == EPERM && writes_asked == 1, "after which a write is refused again");
}

/*
 * ufs_write=1 is not enough: the loader has to offer the same partition from the same block, and that partition has to be the
 * port's own in everything the table says of it. Otherwise nothing takes a write.
 */
static void
partition_must_be_the_ports(void)
{
	static const char *const cases[] = {
		"the loader offers no partition to write into",         /* 0: a loader without ufs_write=1 */
		"the loader offers another partition",                  /* 1 */
		"the loader offers no partition to write into",         /* 2: from another block than the board's */
		"it does not begin where it did",                       /* 3 */
		"it is not the size it was",                            /* 4 */
		"its blocks are not 4096 bytes",                        /* 5 */
		"it is not on the first logical unit",                  /* 6 */
		"darwin is not among the partitions",                   /* 7 */
		"the loader offers no partition to write into",         /* 8: an offer past the table */
		"this board's file does not say which partition is the port's own",     /* 9 */
	};
	const char *which = getenv("UFS_CASE");
	unsigned i = which ? (unsigned)atoi(which) : 0;
	static uint8_t data[4096];
	size_t done = 0;

	loader("ufs_write=1");
	switch (i) {
	case 0: page->write_part_plus_one = 0; break;
	case 1: page->write_part_plus_one = SUPER + 1; break;
	case 2: page->write_first = WRITE_FIRST - 1; break;
	case 3: page->part[DARWIN].start_lba = DARWIN_FIRST + 8; break;
	case 4: page->part[DARWIN].blocks = DARWIN_BLOCKS + 1; break;
	case 5: page->part[DARWIN].block_size = 512; break;
	case 6: page->part[DARWIN].unit = 1; break;
	case 7: snprintf(page->part[DARWIN].name, sizeof(page->part[DARWIN].name), "darwin2"); break;
	case 8: page->write_part_plus_one = PARTS + 1; break;
	default: board = "phone-cmd"; break;            /* (a board with no storage { }) */
	}
	hakios_ufs_init();
	CHECK(logged(cases[i]), "case %u: said why: %s", i, log_text);
	CHECK(!logged("takes writes, whole blocks"), "case %u: and not that anything takes writes: %s", i, log_text);
	CHECK(try_as_root("var_busy", 1) == 0, "(the writer has said it is the one)");
	CHECK(fake_dev_pwrite(i == 7 ? "rufs_darwin2" : "rufs_darwin", data, 4096, AT(WRITE_FIRST), &done) == EROFS && done == 0, "case %u: a write is refused", i);
	CHECK(fake_dev_pwrite("rufs_super", data, 4096, 0, &done) == EROFS, "case %u: on the partition the loader named too", i);
	CHECK(asked_n == 0, "case %u: the loader was asked nothing: %u", i, asked_n);
	CHECK(fake_dev_pread("rufs_super", data, 4096, 0, &done) == 0 && is_disk(SUPER, 0, data, 4096), "case %u: reading goes on as it did", i);
}

/* what the loader refuses or fails is an error to whoever asked, with what did not go */
static void
loader_fails(void)
{
	static uint8_t data[BUFFER + 4096];
	size_t done = 9;

	loader("ufs_write=1");
	hakios_ufs_init();
	CHECK(try_as_root("var_busy", 1) == 0, "(the writer has said it is the one)");
	answer_status = (int64_t)0x8000000000000007ull;         /* (EFI_DEVICE_ERROR) */
	CHECK(fake_dev_pread("rufs_super", data, 4096, 0, &done) == EIO && done == 0, "a read the loader fails: an error, no bytes");
	CHECK(logged("ufs: super: blocks 0..0: the loader's read failed (status 8000000000000007)"), "said: %s", log_text);
	CHECK(fake_dev_pwrite("rufs_darwin", data, 4096, AT(WRITE_FIRST), &done) == EIO && done == 0, "a write it fails: an error, nothing counted as written");
	CHECK(logged("the loader's write failed"), "said: %s", log_text);
	CHECK(n("ufs_errors") == 2 && n("ufs_write_errors") == 1 && n("ufs_writes") == 0, "counted: %llu errors, %llu of writing",
	    (unsigned long long)n("ufs_errors"), (unsigned long long)n("ufs_write_errors"));
	answer_status = 0;
	CHECK(fake_dev_pread("rufs_super", data, 4096, 0, &done) == 0 && done == 4096, "and the next request is asked as any other");
}

/* a loader that stops answering is given up on once, and asked nothing more */
static void
loader_goes_silent(void)
{
	static uint8_t data[4096];
	size_t done = 9;
	unsigned before;

	loader("ufs_write=1");
	hakios_ufs_init();
	CHECK(fake_dev_pread("rufs_super", data, 4096, 0, &done) == 0, "(a read while it answers)");
	silent = true;
	CHECK(fake_dev_pread("rufs_super", data, 4096, AT(1), &done) == EIO && done == 0, "no answer: an error in the end");
	CHECK(logged("ufs: no answer from the loader to request 42 in 20 s: the storage is off from now on"), "said: %s", log_text);
	before = page->ask.request;
	CHECK(try_as_root("var_busy", 1) == 0, "(the writer has said it is the one)");
	CHECK(fake_dev_pread("rufs_super", data, 4096, AT(2), &done) == EIO && fake_dev_pwrite("rufs_darwin", data, 4096, AT(WRITE_FIRST), &done) == EIO,
	    "after that every request is an error at once");
	CHECK(page->ask.request == before, "and nothing more is put into the page: %u, %u", page->ask.request, before);
}

/* while this kernel's own transfer list is in the controller, UEFI's driver must not be asked to ring: neither read nor write */
static void
not_while_the_list_is_in(void)
{
	static uint8_t data[4096];
	size_t done = 9;

	loader("ufs_write=1");
	hakios_ufs_init();
	CHECK(try_as_root("var_busy", 1) == 0, "(the writer has said it is the one)");
	list_in = true;
	CHECK(fake_dev_pread("rufs_super", data, 4096, 0, &done) == EIO && done == 0, "a read: an error");
	CHECK(logged("ufs: super: not asked of the loader while this kernel's own transfer list is in"), "said: %s", log_text);
	CHECK(fake_dev_pwrite("rufs_darwin", data, 4096, AT(WRITE_FIRST), &done) == EIO && done == 0, "a write: an error");
	CHECK(asked_n == 0, "and the loader was asked nothing: %u", asked_n);
	list_in = false;
	CHECK(fake_dev_pwrite("rufs_darwin", data, 4096, AT(WRITE_FIRST), &done) == 0 && writes_asked == 1, "with the list out, the write goes");
}

/* a page that is not the loader's, or that says things no request could be made with: no devices */
static void
page_not_usable(void)
{
	static const char *const cases[] = {
		"is not one this kernel knows", "is not one this kernel knows", "is not one this kernel knows", "is not one this kernel knows",
		"its buffer is not whole blocks of 4096 bytes", "its buffer is not whole blocks of 4096 bytes", "its buffer is not whole blocks of 4096 bytes",
		"a partition's block size is not a power of two", "a partition's block size is not a power of two", "a partition's block size is not a power of two",
		"a partition's size in bytes is more than 64 bits hold", "a partition's name has no end",
	};
	const char *which = getenv("UFS_CASE");
	unsigned i = which ? (unsigned)atoi(which) : 0;

	loader("ufs_write=1");
	switch (i) {
	case 0: page->magic ^= 1; break;
	case 1: page->version = BLOCK_VERSION + 1; break;
	case 2: page->size = sizeof(*page) - 128; break;
	case 3: page->parts = BLOCK_MAX_PARTS + 1; break;
	case 4: page->buffer_size = 0; break;
	case 5: page->buffer_size = 1000; break;
	case 6: page->buffer_pa = 0; break;
	case 7: page->part[BOOT].block_size = 0; break;
	case 8: page->part[SUPER].block_size = 3000; break;
	case 9: page->part[SUPER].block_size = 2 * BUFFER; break;
	case 10: page->part[SUPER].blocks = 1ull << 60; break;
	default: memset(page->part[BOOT].name, 'b', sizeof(page->part[BOOT].name)); break;
	}
	hakios_ufs_init();
	CHECK(logged(cases[i]), "case %u: said: %s", i, log_text);
	CHECK(fake_dev_open("rufs_darwin", FREAD) == -1 && fake_disk_open("ufs_super", FREAD) == -1 && fake_disk_open("ufs_boot", FREAD) == -1,
	    "case %u: no devices", i);
	CHECK(asked_n == 0, "case %u: the loader was asked nothing", i);
}

/* the smallest buffer a page may offer, one block: a read of three blocks is three requests */
static void
a_buffer_of_one_block(void)
{
	static uint8_t data[3 * 4096];
	size_t done = 0;

	loader("");
	page->buffer_size = 4096;
	page->part[BOOT].block_size = 4096;     /* (no partition's blocks may be larger than the buffer) */
	hakios_ufs_init();
	CHECK(fake_dev_pread("rufs_darwin", data, sizeof(data), AT(10), &done) == 0 && done == sizeof(data) &&
	    is_disk(DARWIN, 10 * 4096, data, sizeof(data)), "read: %s", log_text);
	CHECK(asked_n == 3 && asked[0].count == 1 && asked[1].lba == 11 && asked[2].lba == 12 && asked[2].count == 1,
	    "a block a request: %u requests", asked_n);
	CHECK(too_long == 0, "none longer than the buffer");
}

/* a partition as large as 64 bits of bytes hold, to the block: a page to use (one block more is not: page_not_usable) */
static void
the_largest_partition(void)
{
	static uint8_t data[4096];
	size_t done = 0;

	loader("");
	page->part[SUPER].blocks = UINT64_MAX / 4096;
	hakios_ufs_init();
	CHECK(!logged("more than 64 bits hold"), "used: %s", log_text);
	CHECK(fake_dev_pread("rufs_super", data, 4096, AT(1), &done) == 0 && done == 4096, "and read");
}

/* the run is ending: nothing more is asked of the loader */
static void
closing(void)
{
	static uint8_t data[4096];
	size_t done = 9;

	loader("ufs_write=1");
	hakios_ufs_init();
	CHECK(try_as_root("var_busy", 1) == 0, "(the writer has said it is the one)");
	CHECK(fake_dev_pread("rufs_super", data, 4096, 0, &done) == 0, "(a read before)");
	hakios_ufs_close();
	CHECK(fake_dev_pread("rufs_super", data, 4096, AT(1), &done) == EIO && fake_dev_pwrite("rufs_darwin", data, 4096, AT(WRITE_FIRST), &done) == EIO,
	    "after the close: errors");
	CHECK(asked_n == 1, "and the loader saw the one request from before: %u", asked_n);
}

/*
 * the run ends while a write is on its way: its bytes are going into the loader's buffer when the thread that hands the phone back
 * says nothing more is to be asked and finds nothing asked -- then the write must not be asked for after all, for the loader would
 * serve it once the kernel is gone (in the next run, from a buffer it has filled with its own reads by then)
 */
static volatile uint32_t request_at_close;

static void *
closer(void *unused __unused)
{
	hakios_ufs_close();
	request_at_close = page->ask.request;
	return NULL;
}

static void
the_run_ends_meanwhile(void)
{
	pthread_t thread;

	pthread_create(&thread, NULL, closer, NULL);
	pthread_join(thread, NULL);
}

static void
closing_while_a_write_is_on_its_way(void)
{
	static uint8_t data[4096];
	size_t done = 9;

	loader("ufs_write=1");
	hakios_ufs_init();
	CHECK(try_as_root("var_busy", 1) == 0, "(the writer has said it is the one)");
	while_flushing = the_run_ends_meanwhile;
	CHECK(fake_dev_pwrite("rufs_darwin", data, sizeof(data), AT(WRITE_FIRST), &done) == EIO && done == 0, "the write: an error, nothing written");
	usleep(20000);                          /* (time for a loader to see a request, were there one) */
	CHECK(page->ask.request == request_at_close && page->ask.request == 40 && asked_n == 0 && writes_asked == 0,
	    "nothing was asked after the close had found the loader done: request %u, %u at the close, %u asked", page->ask.request,
	    request_at_close, asked_n);
}

/* the data volume's saver is asked on the way out, and waited for no longer than said */
static void *
saver(void *unused __unused)
{
	while (get("var_save") != VAR_SAVE_WANTED) {
		usleep(200);
	}
	(void)try_as_root("var_save", VAR_SAVE_DONE);
	return NULL;
}

static void
saver_is_asked(void)
{
	pthread_t thread;

	loader("ufs_write=1 var_save_ms=400");
	hakios_ufs_init();
	/* the saver's 400 ms in real time: divided by loader()'s 1000 they were 8 ms, and a thread of the
	 * test scheduled later than that on a loaded machine (qemu-aarch64) read as one that does not
	 * answer. The wait ends when the saver answers, so only the part where it does not takes 400 ms. */
	fake_delay_divisor = 1;
	hakios_var_save_on_return();
	CHECK(!logged("var_store:"), "no saver registered: nothing is asked, nothing waited for: %s", log_text);
	CHECK(try_as_root("var_save", VAR_SAVE_DONE) == EINVAL, "done is an answer, not a thing to say unasked");
	CHECK(try_as_root("var_save", VAR_SAVE_IDLE) == 0 && get("var_save") == VAR_SAVE_IDLE, "a saver registers");
	pthread_create(&thread, NULL, saver, NULL);
	hakios_var_save_on_return();
	pthread_join(thread, NULL);
	CHECK(logged("var_store: the run is ending: the data volume is asked for") && logged("var_store: the saver has finished after"),
	    "asked, and its answer taken: %s", log_text);
	/* one that registered and then does not answer */
	CHECK(try_as_root("var_save", VAR_SAVE_NONE) == 0 && try_as_root("var_save", VAR_SAVE_IDLE) == 0, "(registered again)");
	hakios_var_save_on_return();
	CHECK(logged("var_store: the saver did not answer in 400 ms: the store keeps what it had"), "not waited for longer than said: %s", log_text);
}

/* the driver's own checks of a write, behind the character device's: whole blocks, of the one partition, or nothing */
static void
the_writes_own_checks(void)
{
	static uint8_t data[8192];

	loader("ufs_write=1");
	hakios_ufs_init();
	CHECK(ufs_write(DARWIN, AT(WRITE_FIRST) + 512, data, 4096) == EINVAL, "from the middle of a block: refused");
	CHECK(ufs_write(DARWIN, AT(WRITE_FIRST), data, 0) == EINVAL, "nothing at all: refused");
	CHECK(ufs_write(DARWIN, AT(WRITE_FIRST), data, 1000) == EINVAL, "part of a block: refused");
	CHECK(ufs_write(SUPER, AT(1), data, 4096) == EROFS && ufs_write(BOOT, 0, data, 512) == EROFS, "another partition: refused");
	CHECK(writes_asked == 0, "the loader was asked for none: %u", writes_asked);
	CHECK(ufs_write(DARWIN, AT(WRITE_FIRST), data, 4096) == 0 && writes_asked == 1, "a whole block of its own goes");
	ufs_write_restore();
}

/* a read from the start of a block that ends inside one goes through the bounce: not a byte past what was asked for */
static void
reads_short_of_a_block(void)
{
	uint8_t *data = malloc(5000);           /* (the sanitizers see a byte written past it) */

	loader("");
	hakios_ufs_init();
	CHECK(data != NULL && ufs_read(DARWIN, AT(7), data, 5000) == 0 && is_disk(DARWIN, 7 * 4096, data, 5000), "read");
	free(data);
}

/* a read that begins where the one before ended, in the same partition, is counted as following it */
static void
reads_that_follow(void)
{
	static uint8_t data[4096];

	loader("");
	hakios_ufs_init();
	CHECK(ufs_read(DARWIN, AT(10), data, 4096) == 0 && ufs_read(DARWIN, AT(11), data, 4096) == 0 && ufs_sequential == 1,
	    "the second follows the first: %llu", (unsigned long long)ufs_sequential);
	CHECK(ufs_read(SUPER, AT(12), data, 4096) == 0 && ufs_sequential == 1, "where it ended, in another partition: not");
	CHECK(ufs_read(SUPER, AT(20), data, 4096) == 0 && ufs_sequential == 1, "elsewhere in the same: not");
}

/* the driver's devices are its block and its character devices, and only once it is up */
static void
its_devices(void)
{
	loader("");
	CHECK(!hakios_ufs_dev(makedev(0, 2)), "none before it is up");
	hakios_ufs_init();
	CHECK(ufs_bmajor >= 0 && ufs_cmajor >= 0 && ufs_bmajor != ufs_cmajor, "both made: %d, %d", ufs_bmajor, ufs_cmajor);
	CHECK(hakios_ufs_dev(makedev(ufs_bmajor, 2)) && hakios_ufs_dev(makedev(ufs_cmajor, 2)), "the block and the character device");
	CHECK(!hakios_ufs_dev(makedev(ufs_bmajor + ufs_cmajor + 7, 2)), "not another driver's");
}

/* the report: the writing line when the store takes writes, none when it does not */
static void
the_report(void)
{
	loader("ufs_write=1");
	hakios_ufs_init();
	hakios_ufs_report("now");
	CHECK(logged("ufs: now: 0 requests") && logged("ufs: now: 0 writes into darwin, 0 bytes"), "said: %s", log_text);
}

static void
the_report_read_only(void)
{
	loader("");
	hakios_ufs_init();
	hakios_ufs_report("now");
	CHECK(logged("ufs: now: 0 requests") && !logged("writes into darwin"), "said: %s", log_text);
}

/* a loader that was not asked for the storage: nothing */
static void
off_without_the_loader(void)
{
	loader("");
	boot_args = "ufs_write=1";
	hakios_ufs_init();
	CHECK(log_text[0] == 0 && fake_dev_open("rufs_darwin", FREAD) == -1, "no devices, nothing said: %s", log_text);
	hakios_ufs_close();
	hakios_var_save_on_return();
	CHECK(log_text[0] == 0 && asked_n == 0, "nor on the way out: %s", log_text);
}

/* ---- the way between the loader and this kernel's own driver ------------------------------------------------ */

/* darwin through this kernel's own driver, from where its unit has it; a read of it that fails, and through the loader from
 * then on, the driver's list put out */
static void
through_its_own_driver(void)
{
	static uint8_t data[3 * 4096];
	size_t done = 0;

	loader("");
	hakios_ufs_init();
	ufs_lun[DARWIN] = 0;
	ufs_lun_offset[DARWIN] = DARWIN_ON_ITS_UNIT;
	ufs_native_on = true;
	native_error = 0;
	CHECK(fake_dev_pread("rufs_darwin", data, sizeof(data), AT(5) + 100, &done) == 0 && done == sizeof(data) &&
	    is_disk(DARWIN, 5 * 4096 + 100, data, sizeof(data)), "read through it: %s", log_text);
	CHECK(native_reads == 1 && asked_n == 0, "the loader asked nothing: %u reads, %u asked", native_reads, asked_n);
	native_error = EIO;
	memset(data, 0, sizeof(data));
	CHECK(fake_dev_pread("rufs_darwin", data, sizeof(data), AT(7), &done) == 0 && is_disk(DARWIN, 7 * 4096, data, sizeof(data)),
	    "a read that failed there, made through the loader: %s", log_text);
	CHECK(!ufs_native_on && ufs_native_fallbacks == 1 && switched_out == 1 && asked_n >= 1, "through the loader from now on, the "
	    "list out: %llu, %u", (unsigned long long)ufs_native_fallbacks, switched_out);
	CHECK(logged("ufs: darwin: bytes 28672..40959: this kernel's own read failed (5); through the loader from now on"), "said: %s",
	    log_text);
	native_reads = 0;
	CHECK(fake_dev_pread("rufs_darwin", data, 4096, AT(9), &done) == 0 && native_reads == 0, "and not tried again");
}

/* a partition its own driver does not know the unit of goes through the loader */
static void
a_unit_not_known(void)
{
	static uint8_t data[4096];
	size_t done = 0;

	loader("");
	hakios_ufs_init();
	ufs_native_on = true;
	native_error = 0;
	CHECK(fake_dev_pread("rufs_super", data, sizeof(data), AT(1), &done) == 0 && is_disk(SUPER, 4096, data, sizeof(data)),
	    "read: %s", log_text);
	CHECK(native_reads == 0 && asked_n == 1 && ufs_native_on, "through the loader, the driver still on");
}

/* a write has the driver's list out for its length: reads meanwhile through the loader, not a failure; closed, the list back */
static void
writing_has_its_list_out(void)
{
	static uint8_t data[4096], back[4096];
	size_t done = 0;

	loader("ufs_write=1");
	hakios_ufs_init();
	ufs_lun[DARWIN] = 0;
	ufs_lun_offset[DARWIN] = DARWIN_ON_ITS_UNIT;
	ufs_native_on = true;
	native_error = 0;
	switch_in_error = 0;
	memset(data, 0x3c, sizeof(data));
	CHECK(try_as_root("var_busy", 1) == 0 && fake_dev_open("rufs_darwin", FREAD | FWRITE) == 0, "(the writer, and its device)");
	CHECK(fake_dev_pwrite("rufs_darwin", data, sizeof(data), AT(WRITE_FIRST), &done) == 0, "written: %s", log_text);
	CHECK(switched_out == 1 && !ufs_native_on && ufs_write_busy, "the list out for the write: %u", switched_out);
	native_error = EIO;                     /* (its list out: a read there would fail) */
	CHECK(fake_dev_pread("rufs_darwin", back, sizeof(back), AT(3), &done) == 0 && is_disk(DARWIN, 3 * 4096, back, sizeof(back)),
	    "a read meanwhile, through the loader");
	CHECK(ufs_native_fallbacks == 0 && native_reads == 0, "not a failure: %llu", (unsigned long long)ufs_native_fallbacks);
	CHECK(fake_dev_pwrite("rufs_darwin", data, sizeof(data), AT(WRITE_FIRST + 1), &done) == 0 && switched_out == 1,
	    "a second write: the list stays out (%u)", switched_out);
	CHECK(fake_dev_close("rufs_darwin") == 0, "closed");
	CHECK(switched_in == 1 && ufs_native_on && !ufs_write_busy, "the list back in, reads through it again: %u", switched_in);
}

/*
 * a read that comes in while the writing is over and the list goes back in: it goes the loader's way (the list was out when it
 * looked), waits for the mailbox the switch holds, and finds the list in -- and then goes through the list, not an error
 */
static uint8_t reader_data[2 * 4096];
static volatile int reader_error = -1;
static volatile bool reader_started;

static void *
reader(void *unused __unused)
{
	size_t done = 0;

	reader_started = true;
	reader_error = fake_dev_pread("rufs_darwin", reader_data, sizeof(reader_data), AT(11), &done);
	if (reader_error == 0 && done != sizeof(reader_data)) {
		reader_error = -2;
	}
	return NULL;
}

static pthread_t reader_thread;

static void
a_reader_arrives(void)
{
	list_in = true;                         /* (the switch itself: the list is in from here on) */
	pthread_create(&reader_thread, NULL, reader, NULL);
	while (!reader_started) {
		usleep(100);
	}
	usleep(50000);                          /* (long enough for it to be waiting for the mailbox) */
}

static void
a_read_while_the_list_goes_back(void)
{
	static uint8_t data[4096];
	size_t done = 0;

	loader("ufs_write=1");
	hakios_ufs_init();
	ufs_lun[DARWIN] = 0;
	ufs_lun_offset[DARWIN] = DARWIN_ON_ITS_UNIT;
	ufs_native_on = true;
	native_error = 0;
	switch_in_error = 0;
	memset(data, 0x5a, sizeof(data));
	CHECK(try_as_root("var_busy", 1) == 0 && fake_dev_open("rufs_darwin", FREAD | FWRITE) == 0, "(the writer, and its device)");
	CHECK(fake_dev_pwrite("rufs_darwin", data, sizeof(data), AT(WRITE_FIRST), &done) == 0 && switched_out == 1 && !list_in, "written, the list out");
	while_switching_in = a_reader_arrives;
	CHECK(fake_dev_close("rufs_darwin") == 0 && switched_in == 1 && ufs_native_on, "closed: the list back in");
	pthread_join(reader_thread, NULL);
	CHECK(reader_error == 0 && is_disk(DARWIN, 11 * 4096, reader_data, sizeof(reader_data)),
	    "the read that came in meanwhile has its bytes, not an error: %d (%s)", reader_error, log_text);
	CHECK(ufs_native_fallbacks == 0, "and it is no failure of the list's: %llu", (unsigned long long)ufs_native_fallbacks);
}

/* which partitions ufs_check=1 takes for an image's: the name, or the name with its slot (_a, _b), and nothing else */
static void
reference_names(void)
{
	static const struct { const char *name; bool is; } names[] = {
		{ "tz", true }, { "tz_a", true }, { "tz_b", true }, { "tz_c", false }, { "tz_", false }, { "tz_ab", false }, { "tzz", false },
		{ "t", false }, { "xtz", false }, { "tz_A", false }, { "", false },
	};

	for (unsigned i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
		CHECK(ufs_is_reference(names[i].name, "tz") == names[i].is, "\"%s\": %s", names[i].name, names[i].is ? "tz's" : "not tz's");
	}
}

/* ---- requests that do not wait --------------------------------------------------------------------------- */

/* (darwin is counted in its own 4 KB blocks) a file system's read-ahead: the requests return at once and are served by the driver's threads, each with its own bytes */
static void
read_ahead_by_its_threads(void)
{
	static uint8_t data[8][3 * 4096];
	static struct buf requests[8];
	bool all = false;

	loader("");
	hakios_ufs_init();
	CHECK(logged("ufs: 4 threads serve the requests that do not wait"), "said: %s", log_text);
	for (unsigned i = 0; i < 8; i++) {
		CHECK(fake_disk_read_async("ufs_darwin", 20 + 7 * i, data[i], sizeof(data[i]), &requests[i]) == 0, "asked %u", i);
	}
	for (int waited = 0; !all && waited < 5000; waited++) {
		all = true;
		for (unsigned i = 0; i < 8; i++) {
			all &= requests[i].done;
		}
		usleep(1000);
	}
	CHECK(all, "all eight done");
	for (unsigned i = 0; i < 8; i++) {
		CHECK(requests[i].error == 0 && requests[i].resid == 0 && is_disk(DARWIN, (20 + 7 * i) * 4096ull, data[i], sizeof(data[i])),
		    "request %u: its bytes (error %d, resid %u)", i, requests[i].error, requests[i].resid);
	}
	CHECK(ufs_async == 8 && ufs_async_inline == 0 && ufs_queue_most >= 1, "eight through the queue: %llu", (unsigned long long)ufs_async);
	hakios_ufs_report("now");
	CHECK(logged("ufs: now: 8 requests that do not wait served by this driver's threads"), "reported: %s", log_text);
}

/* ufs_workers=0: each request served in the thread that asks, done when the call returns, as before */
static void
no_threads(void)
{
	static uint8_t data[4096];
	static struct buf request;

	loader("ufs_workers=0");
	hakios_ufs_init();
	CHECK(!logged("threads serve the requests"), "none started: %s", log_text);
	CHECK(fake_disk_read_async("ufs_darwin", 30, data, sizeof(data), &request) == 0 && request.done && request.error == 0 &&
	    is_disk(DARWIN, 30 * 4096, data, sizeof(data)), "done in the asker's thread");
	CHECK(ufs_async == 0, "none queued: %llu", (unsigned long long)ufs_async);
}

/* a request that waits is served in its own thread, whatever threads there are */
static void
a_request_that_waits(void)
{
	static uint8_t data[4096];
	size_t resid = 0;

	loader("");
	hakios_ufs_init();
	CHECK(fake_disk_read("ufs_darwin", 31, data, sizeof(data), &resid) == 0 && resid == 0 && is_disk(DARWIN, 31 * 4096, data,
	    sizeof(data)) && ufs_async == 0, "served at once, not queued");
}

/* ---- (core8) the DSU image through its extents (ufs_hci4=1) ---------------------------------------------------- */

static void
put32(uint8_t *p, uint32_t v)
{
	memcpy(p, &v, 4);
}

static void
put64(uint8_t *p, uint64_t v)
{
	memcpy(p, &v, 8);
}

/* An lp_metadata as libfiemap writes one for a DSU image, at block `block` of the metadata partition: a geometry block,
 * then the header and its tables -- "scratch" with one extent, then system_gsi with the model's */
static void
lp_metadata_at(unsigned block, uint32_t source_of_the_last)
{
	uint8_t *g = meta_image + block * 4096, *h = g + 4096, *t = h + 128;
	uint32_t extents = 1 + dsu_model_n;

	memset(g, 0, 2 * 4096);
	put32(g, 0x616c4467u);                  /* LP_METADATA_GEOMETRY_MAGIC */
	put32(h, 0x414c5030u);                  /* LP_METADATA_HEADER_MAGIC */
	put32(h + 8, 128);                      /* header_size */
	put32(h + 44, 2 * 52 + extents * 24);   /* tables_size */
	put32(h + 80, 0), put32(h + 84, 2), put32(h + 88, 52);                  /* partitions: offset, count, entry size */
	put32(h + 92, 2 * 52), put32(h + 96, extents), put32(h + 100, 24);       /* extents */
	memcpy(t, "scratch", 8);
	put32(t + 40, 0), put32(t + 44, 1);
	memcpy(t + 52, "system_gsi", 11);
	put32(t + 52 + 40, 1), put32(t + 52 + 44, dsu_model_n);
	put64(t + 104, 8), put32(t + 104 + 8, 0), put64(t + 104 + 12, 520000), put32(t + 104 + 20, 0);
	for (unsigned x = 0; x < dsu_model_n; x++) {
		uint8_t *e = t + 104 + (1 + x) * 24;

		put64(e, dsu_model[x].count);
		put32(e + 8, 0);                /* linear */
		put64(e + 12, dsu_model[x].sector);
		put32(e + 20, x + 1 == dsu_model_n ? source_of_the_last : 0);
	}
}

/* the loader's table with the three more entries, the metadata as `copies` copies of it */
static void
dsu_loader(unsigned copies)
{
	loader("");
	memset(meta_image, 0, sizeof(meta_image));
	for (unsigned c = 0; c < copies; c++) {
		lp_metadata_at(3 + 20 * c, 0);
	}
	page->parts = PARTS_DSU;
	partition(METADATA, "metadata", 4096, META_BLOCKS, 1000, 0);
	partition(USERDATA, "userdata", 4096, USERDATA_BLOCKS, USERDATA_ON_ITS_UNIT / 4096, 0);
	partition(DSU_IMAGE, "dsu", 4096, dsu_model_bytes() / 4096, 0, BLOCK_PART_DSU);
	page->part[DSU_IMAGE].unit = 0xffff;
	ufs_hci4 = 1;
	hakios_ufs_init();
}

/* the image read both ways -- through the loader, through the extents -- is the same, and the model's, across every seam */
static void
dsu_through_its_extents(void)
{
	static uint8_t mine[3 << 20], theirs[3 << 20];
	const struct { uint64_t at, len; } spans[] = {
		{ 0, 4096 }, { 100, 5000 }, { (4u << 20) - 4096, 8192 }, { (4u << 20) - 7, 3 << 20 }, { (5u << 20) - 1, 2 },
		{ (5u << 20) + 8191, 1 }, { (5u << 20) - 100, 8192 + 200 }, { 0, 3 << 20 }, { (7u << 20) + 8192 - 4096, 4096 },
	};

	dsu_loader(2);
	CHECK(ufs_dsu_find(ufs_read_mailbox) && ufs_dsu_part == DSU_IMAGE && ufs_dsu_n == 4 && ufs_dsu_bytes == dsu_model_bytes(),
	    "found: part %u, %u extents, %llu bytes: %s", ufs_dsu_part, ufs_dsu_n, (unsigned long long)ufs_dsu_bytes, log_text);
	CHECK(logged("4 extents in userdata (2 copies of the metadata, all the same"), "said: %s", log_text);
	CHECK(ufs_dsu_ext[1].image_at == 4u << 20 && ufs_dsu_ext[1].unit_at == USERDATA_ON_ITS_UNIT + 8 * 512 &&
	    ufs_dsu_ext[3].len == 2u << 20, "the table");
	CHECK(!ufs_dsu_map() && !ufs_dsu_native, "not mapped while userdata's unit is not known");
	ufs_lun[USERDATA] = 0;                  /* (as ufs_native_map leaves it: unit 0 is LUN 0) */
	CHECK(ufs_dsu_map() && ufs_dsu_native && ufs_lun[DSU_IMAGE] == 0, "mapped");
	native_error = 0;                       /* (the stand-in of this kernel's driver reads from here on) */
	for (unsigned i = 0; i < sizeof(spans) / sizeof(spans[0]); i++) {
		bool model = true;

		memset(mine, 0, spans[i].len);
		memset(theirs, 1, spans[i].len);
		CHECK(ufs_read_native(DSU_IMAGE, spans[i].at, mine, spans[i].len) == 0, "read through the extents: span %u", i);
		CHECK(ufs_read_mailbox(DSU_IMAGE, spans[i].at, theirs, spans[i].len) == 0, "read through the loader: span %u", i);
		for (uint64_t b = 0; b < spans[i].len; b++) {
			model &= mine[b] == dsu_byte(spans[i].at + b);
		}
		CHECK(memcmp(mine, theirs, spans[i].len) == 0 && model, "span %u (%llu bytes from %llu): the same both ways, the model's", i,
		    (unsigned long long)spans[i].len, (unsigned long long)spans[i].at);
	}
	CHECK(ufs_read_native(DSU_IMAGE, dsu_model_bytes() - 10, mine, 11) == EINVAL, "nothing past the image");
	/* and a program's read of /dev/rufs_dsu, the driver's way on */
	{
		size_t done = 0;
		unsigned before = native_reads;

		ufs_native_on = true;
		native_error = 0;
		CHECK(fake_dev_pread("rufs_dsu", mine, 8192, AT(1023), &done) == 0 && done == 8192 && native_reads > before, "read");
		for (uint64_t b = 0; b < 8192; b++) {
			if (mine[b] != dsu_byte(1023 * 4096 + b)) {
				CHECK(false, "byte %llu of the device's read", (unsigned long long)b);
				break;
			}
		}
	}
}

/* what is not taken: copies that differ, an extent off userdata or on another device, a sum other than the loader's */
static void
dsu_not_taken(void)
{
	const char *c = getenv("UFS_CASE");
	int k = c != NULL ? atoi(c) : 0;

	if (k == 0) {
		dsu_loader(2);
		dsu_model[3].count -= 8;        /* (a third copy, written later, that differs) */
		lp_metadata_at(50, 0);
		dsu_model[3].count += 8;
		CHECK(!ufs_dsu_find(ufs_read_mailbox) && logged("two different copies of the metadata"), "refused: %s", log_text);
	} else if (k == 1) {
		dsu_model[2].sector = USERDATA_BLOCKS * 8 - 8;  /* (16 sectors from 8 before userdata's end) */
		dsu_loader(1);
		CHECK(!ufs_dsu_find(ufs_read_mailbox) && logged("not inside it"), "refused: %s", log_text);
	} else if (k == 2) {
		dsu_loader(1);
		lp_metadata_at(3, 1);           /* (the last extent on block device 1) */
		CHECK(!ufs_dsu_find(ufs_read_mailbox) && logged("not on userdata"), "refused: %s", log_text);
	} else if (k == 3) {
		dsu_loader(1);
		page->part[DSU_IMAGE].blocks -= 1;   /* (the loader's entry a block short) */
		CHECK(!ufs_dsu_find(ufs_read_mailbox) && logged("do not add up"), "refused: %s", log_text);
	} else if (k == 4) {
		dsu_loader(0);
		CHECK(!ufs_dsu_find(ufs_read_mailbox) && logged("no lp_metadata with a system_gsi"), "refused: %s", log_text);
	} else {
		/* no DSU image at all: nothing to map, and nothing that must be */
		loader("");
		ufs_hci4 = 1;
		hakios_ufs_init();
		CHECK(ufs_dsu_find(ufs_read_mailbox) && ufs_dsu_part == BLOCK_MAX_PARTS && ufs_dsu_map() && !ufs_dsu_native, "nothing to do");
	}
	CHECK(!ufs_dsu_native, "never mapped");
}

/* ---- (core8 stage 2) writes of this kernel's own, the controller its own, the log window --------------------------- */

/* osfmk/arm64/loader_return.c's live log, as ufs.c reads it */
#define LOG_HEAD        (256u << 10)
#define LOG_RING        (1024u << 10)
static char live_log[LOG_HEAD + LOG_RING];
static uint32_t live_len, live_ring_at;
static bool live_wrapped;
struct loader_live loader_live = {
	.magic = 0x214556494c554e58ULL, .log = live_log, .log_len = &live_len, .log_ring_at = &live_ring_at,
	.log_wrapped = &live_wrapped, .log_head = LOG_HEAD, .log_ring = LOG_RING,
};

static void
live_say(const char *s)
{
	for (; *s != 0; s++) {
		if (live_len < LOG_HEAD) {
			live_log[live_len++] = *s;
		} else {
			live_log[LOG_HEAD + live_ring_at] = *s;
			live_ring_at = (live_ring_at + 1) % LOG_RING;
			live_wrapped |= live_ring_at == 0;
			live_len = LOG_HEAD + (live_wrapped ? LOG_RING : live_ring_at);
		}
	}
}

enum { BOOTB = PARTS_DSU, PARTS_S2 };
#define S2_WRITE_FIRST          262144ull       /* (the loader's own bound for darwin: at least 1 GiB in) */
#define KLOG_BLOCK              (BOOTB_FIRST + (88ull << 20) / 4096)

/* a GPT for the unit, as the loader's table has its partitions (the CRCs right, or `wrong` one) */
static void
gpt_make(int wrong)
{
	uint8_t *h = gpt_image + 4096, *e = gpt_image + 2 * 4096;
	unsigned n = 0;

	memset(gpt_image, 0, sizeof(gpt_image));
	for (uint32_t i = 0; i < page->parts; i++) {
		volatile struct loader_block_part *p = &page->part[i];

		if ((p->flags & (BLOCK_PART_UNIT | BLOCK_PART_DSU)) != 0 || p->unit != 0) {
			continue;
		}
		memset(e + n * 128, 0x11, 16);          /* (a type) */
		put64(e + n * 128 + 32, p->start_lba + (wrong == 2 && i == SUPER ? 1 : 0));
		put64(e + n * 128 + 40, p->start_lba + p->blocks - 1);
		for (unsigned k = 0; k < 36 && p->name[k] != 0; k++) {
			e[n * 128 + 56 + 2 * k] = (uint8_t)p->name[k];
		}
		n++;
	}
	memcpy(h, "EFI PART", 8);
	put32(h + 8, 0x10000);
	put32(h + 12, 92);
	put64(h + 24, 1);
	put64(h + 72, 2);
	put32(h + 80, 16);
	put32(h + 84, 128);
	put32(h + 88, (uint32_t)crc32(0, e, 16 * 128));
	put32(h + 16, (uint32_t)crc32(0, h, 92) ^ (wrong == 1 ? 1u : 0u));
}

/*
 * The phone of popsicle as stage 2 sees it: darwin the DSU image (1 GiB of system, then the store, 13 MiB here), the loader
 * offering it for writes from block S2_WRITE_FIRST on, the unit with a GPT, boot_b on it; this kernel's own driver taking
 * the controller (the stand-ins) -- with ufs_native=1 ufs_hci4=1 and what `arguments` adds.
 */
static void
s2_loader(const char *arguments)
{
	static char line[300];
	static const struct { uint64_t sector, count; } model[] = {
		{ 409600, 8192 }, { 8, 2048 }, { 200000, 16 }, { 3000000, 2097152 }, { 600000, 16384 },
	};

	for (unsigned x = 0; x < 5; x++) {
		dsu_model[x].sector = model[x].sector;
		dsu_model[x].count = model[x].count;
	}
	dsu_model_n = 5;
	if (arguments[0] == '!') {
		snprintf(line, sizeof(line), "ufs_hci4_wait=0 ufs_write=1 %s", arguments + 1);  /* (c8=: no long names) */
	} else {
		snprintf(line, sizeof(line), "ufs_native=1 ufs_hci4=1 ufs_hci4_wait=0 ufs_write=1 %s", arguments);
	}
	loader(line);
	memset(meta_image, 0, sizeof(meta_image));
	lp_metadata_at(3, 0);
	page->parts = PARTS_S2;
	partition(DARWIN, "system_a", 4096, DARWIN_BLOCKS, DARWIN_FIRST, 0);
	partition(METADATA, "metadata", 4096, META_BLOCKS, META_ON_ITS_UNIT / 4096, 0);
	partition(USERDATA, "userdata", 4096, USERDATA_BLOCKS, USERDATA_ON_ITS_UNIT / 4096, 0);
	partition(DSU_IMAGE, "darwin", 4096, dsu_model_bytes() / 4096, 0, BLOCK_PART_DSU);
	page->part[DSU_IMAGE].unit = 0xffff;
	partition(BOOTB, "boot_b", 4096, BOOTB_BLOCKS, BOOTB_FIRST, 0);
	partition(BOOT, "boot", 4096, 64, 2048, 0);
	page->write_part_plus_one = DSU_IMAGE + 1;
	page->write_first = S2_WRITE_FIRST;
	dsu_write_part = DSU_IMAGE;
	s2_model = true;
	gpt_make(0);
	probe_ok = true;
	switch_in_error = 0;
	native_error = 0;
}

static bool
image_is(uint64_t at, const uint8_t *b, uint64_t len)
{
	static uint8_t got[64 * 4096];

	return len <= sizeof(got) && image_read(at, got, len) && memcmp(got, b, len) == 0;
}

static void
fill(uint8_t *b, uint64_t n, uint8_t seed)
{
	for (uint64_t i = 0; i < n; i++) {
		b[i] = (uint8_t)(i * 29 + seed + i / 4096);
	}
}

/* the system part of the image (blocks before write_first) is in no window: its pieces on the unit, against the plan */
static bool
system_in_no_window(const struct ufshc_window *w, uint32_t n)
{
	for (uint64_t b = 0; b < S2_WRITE_FIRST; b += 1) {
		uint64_t u = image_to_unit(b * 4096) / 4096;

		for (uint32_t i = 0; i < n; i++) {
			if (u >= w[i].first && u < w[i].first + w[i].blocks) {
				return false;
			}
		}
	}
	return true;
}

/* the darwin bytes across the seam of the last two extents (8 blocks: 4 on each side) */
#define SEAM            ((dsu_model_bytes() - 16384ull * 512) - 4 * 4096)

/* ufs_nw=1: the native write a run with ufs_nwr=1 would make is worked out and said; everything goes through the loader */
static void
s2_dry_run(void)
{
	static uint8_t b[8 * 4096];

	s2_loader("ufs_nw=1");
	hakios_ufs_init();
	CHECK(ufs_native_on && ufs_dsu_native && ufs_write_part == DSU_IMAGE && ufs_write_first == S2_WRITE_FIRST, "mapped: %s", log_text);
	CHECK(logged("the store's windows: 2 on LUN 0, 3330 blocks"), "the plan: %s", log_text);
	CHECK(ufs_plan_n == 2 && system_in_no_window(ufs_plan, ufs_plan_n), "the system part in none of its windows");
	CHECK(!win_sealed && !writes_on, "no windows given to the driver: nothing natively");
	fill(b, sizeof(b), 1);
	CHECK(ufs_write(DSU_IMAGE, SEAM, b, sizeof(b)) == 0, "written: %s", log_text);
	CHECK(writes_asked >= 1 && native_w_n == 0, "through the loader, nothing natively: %u, %u", writes_asked, native_w_n);
	CHECK(ufs_nw_planned == 1 && ufs_nw_pieces == 2 && ufs_nw_refused == 0, "planned: %llu, %llu pieces, %llu refused",
	    (unsigned long long)ufs_nw_planned, (unsigned long long)ufs_nw_pieces, (unsigned long long)ufs_nw_refused);
	CHECK(logged("would be written natively (WRITE(10) FUA, then SYNCHRONIZE CACHE)"), "said: %s", log_text);
	CHECK(image_is(SEAM, b, sizeof(b)), "the loader wrote it, through the extents");
	CHECK(ufs_write(DSU_IMAGE, (S2_WRITE_FIRST - 1) * 4096, b, 4096) == EROFS, "the system part: never");
}

/* ufs_nw=2: the loader's writes read back natively once the list is in again; the same, different, written over */
static void
s2_shadow(void)
{
	static uint8_t b[8 * 4096], c2[4 * 4096];
	const char *c = getenv("UFS_CASE");
	int k = c != NULL ? atoi(c) : 0;

	s2_loader("ufs_nw=2");
	hakios_ufs_init();
	fill(b, sizeof(b), 2);
	fill(c2, sizeof(c2), 9);
	loader_writes_wrong = k == 1;
	CHECK(ufs_write(DSU_IMAGE, SEAM, b, sizeof(b)) == 0, "written");
	CHECK(!list_in && switched_out == 1, "the list out for it");
	if (k == 2) {
		CHECK(ufs_write(DSU_IMAGE, SEAM + 2 * 4096, c2, sizeof(c2)) == 0, "written over");
	} else {
		CHECK(ufs_write(DSU_IMAGE, (S2_WRITE_FIRST + 10) * 4096, c2, sizeof(c2)) == 0, "another");
	}
	ufs_write_restore();
	CHECK(list_in && native_w_n == 0, "the list in again; nothing written natively");
	if (k == 0) {
		CHECK(ufs_shadow_checked == 2 && ufs_shadow_bad == 0 && logged("all the same"), "the same: %s", log_text);
	} else if (k == 1) {
		CHECK(ufs_shadow_bad == 2 && logged("SOME DIFFERENT") && logged("read back natively DIFFERENT"), "different: %s", log_text);
	} else {
		CHECK(ufs_shadow_checked == 1 && ufs_shadow_bad == 0, "the one written over not compared: %llu",
		    (unsigned long long)ufs_shadow_checked);
	}
}

/* the list back in by itself, 2 s after the last write (ramfs on flash never closes the device) */
static void
s2_idle_restore(void)
{
	static uint8_t b[4096];

	s2_loader("");
	hakios_ufs_init();
	CHECK(ufs_restore_call != NULL, "the timer made");
	CHECK(ufs_write(DSU_IMAGE, S2_WRITE_FIRST * 4096, b, sizeof(b)) == 0 && !list_in, "written, the list out");
	for (int i = 0; i < 400 && !list_in; i++) {
		usleep(10000);
	}
	CHECK(list_in && ufs_native_on && !ufs_write_out, "in again, reads natively, without a close");
}

/* ufs_nwr=1: natively -- the pieces cut by the extents, a flush, read back; one that reads back wrong: the loader again */
static void
s2_native_writes(void)
{
	static uint8_t b[8 * 4096], d[4 * 4096];
	const char *c = getenv("UFS_CASE");
	int k = c != NULL ? atoi(c) : 0;

	s2_loader("ufs_nwr=1");
	hakios_ufs_init();
	CHECK(win_sealed && writes_on && win_n == 2 && ufs_nwr_on && system_in_no_window(win, win_n), "the windows: %s", log_text);
	fill(b, sizeof(b), 3);
	native_writes_wrong = k == 1;
	CHECK(ufs_write(DSU_IMAGE, SEAM, b, sizeof(b)) == 0, "written: %s", log_text);
	if (k == 0) {
		CHECK(writes_asked == 0 && native_w_n == 2 && native_w_outside == 0 && native_syncs == 1, "natively, two pieces, one flush:"
		    " %u asked, %u, %u, %u", writes_asked, native_w_n, native_w_outside, native_syncs);
		CHECK(native_w[0].blocks == 4 && native_w[1].blocks == 4 && image_is(SEAM, b, sizeof(b)), "the bytes where they belong");
		CHECK(list_in && switched_out == 0 && ufs_nw_native == 1, "the list never out");
		fill(d, sizeof(d), 4);
		CHECK(ufs_write(DSU_IMAGE, dsu_model_bytes() - sizeof(d), d, sizeof(d)) == 0 && image_is(dsu_model_bytes() - sizeof(d), d,
		    sizeof(d)), "the image's last blocks");
		CHECK(ufs_write(DSU_IMAGE, dsu_model_bytes() - 4096, d, sizeof(d)) == EROFS && native_w_n == 3, "nothing past its end");
		CHECK(ufs_write(DSU_IMAGE, (S2_WRITE_FIRST - 1) * 4096, d, 8192) == EROFS && native_w_n == 3, "nor before write_first");
	} else {
		CHECK(!ufs_nwr_on && !writes_on && logged("read back natively DIFFERENT") && logged("native writes OFF"), "off: %s", log_text);
		CHECK(writes_asked >= 1 && image_is(SEAM, b, sizeof(b)), "and through the loader instead, right");
	}
}

/* a native write a window would not take: the driver's refusal is an error like another -- through the loader */
static void
s2_window_refuses(void)
{
	static uint8_t b[4096];

	s2_loader("ufs_nwr=1");
	hakios_ufs_init();
	win[0].blocks = 1;                      /* (the driver's windows narrower than ufs.c's plan: its refusal is what counts) */
	win[1].blocks = 1;
	CHECK(ufs_write(DSU_IMAGE, (S2_WRITE_FIRST + 100) * 4096, b, sizeof(b)) == 0 && native_w_outside == 1 && writes_asked >= 1,
	    "refused natively, through the loader: %s", log_text);
}

/* not taken: no ufs_write=1, or the DSU image not mapped -- then no window, nothing natively */
static void
s2_not_taken(void)
{
	s2_loader("ufs_nwr=1 ufs_nw=1");
	page->write_part_plus_one = 0;          /* (a loader started without ufs_write=1) */
	hakios_ufs_init();
	CHECK(ufs_write_part < 0 && !win_sealed && ufs_nw == 0 && ufs_nwr == 0 && logged("ufs: nw: off"), "off: %s", log_text);
}

/* two of the image's extents on the same blocks of the unit: not mapped, nothing through them */
static void
s2_extents_overlap(void)
{
	s2_loader("ufs_nwr=1");
	dsu_model[4].sector = 3000000 + 2097152 - 8;    /* (the last extent's first block the one before's last) */
	lp_metadata_at(3, 0);
	hakios_ufs_init();
	CHECK(!ufs_dsu_native && logged("two of its extents overlap on the unit") && !win_sealed, "refused: %s", log_text);
}

/* the log window: blank taken, changed blocks only, the header last; the end said */
static void
s2_klog(void)
{
	struct ufs_klog_header h;
	uint8_t blk[4096];
	unsigned before;

	live_say("first words of the run\n");
	s2_loader("ufs_klog=1 ufs_klog_secs=600");
	hakios_ufs_init();
	CHECK(ufs_klog_part == BOOTB && ufs_klog_writing && win_sealed && win_n == 1 && win[0].first == KLOG_BLOCK && win[0].blocks == 512,
	    "the window: %s", log_text);
	CHECK(logged("blank; written every few seconds"), "said: %s", log_text);
	lck_mtx_lock(&ufs_klog_mtx);
	ufs_klog_round(1);
	lck_mtx_unlock(&ufs_klog_mtx);
	CHECK(unit_read(KLOG_BLOCK * 4096, blk, 4096) && memcmp(blk, "IOSHKLG1", 8) == 0, "the header");
	memcpy(&h, blk, sizeof(h));
	CHECK(h.crc == ufs_klog_crc(&h) && h.state == 1 && h.head_len == live_len && h.seq == 1, "its fields");
	CHECK(unit_read((KLOG_BLOCK + 1) * 4096, blk, 4096) && memcmp(blk, live_log, live_len) == 0, "the head");
	CHECK(native_w_n == 2 && native_w[0].lba == KLOG_BLOCK + 1 && native_w[1].lba == KLOG_BLOCK && native_syncs == 1,
	    "the changed block, then the header, then a flush: %u", native_w_n);
	before = native_w_n;
	lck_mtx_lock(&ufs_klog_mtx);
	ufs_klog_round(1);
	lck_mtx_unlock(&ufs_klog_mtx);
	CHECK(native_w_n == before, "nothing changed: nothing written");
	for (unsigned i = 0; i < 64; i++) {
		live_say("0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef"
		    "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef01234567\n");
	}
	live_say("the last words\n");
	lck_mtx_lock(&ufs_klog_mtx);
	ufs_klog_round(1);
	lck_mtx_unlock(&ufs_klog_mtx);
	CHECK(native_w_n == before + 2, "only the changed run and the header: %u", native_w_n - before);
	for (uint32_t i = 0; i < native_w_n && i < NATIVE_KEPT; i++) {
		CHECK(native_w[i].lun == 0 && native_w[i].lba >= KLOG_BLOCK && native_w[i].lba + native_w[i].blocks <= KLOG_BLOCK + 321,
		    "write %u inside what the log uses", i);
	}
	hakios_var_save_on_return();
	CHECK(unit_read(KLOG_BLOCK * 4096, blk, 4096), "read");
	memcpy(&h, blk, sizeof(h));
	CHECK(h.state == 2 && h.crc == ufs_klog_crc(&h) && logged("rounds,"), "ended in order: %s", log_text);
}

/* the log window not blank and not this log's, or this log's from a run before, or looked at only, or no boot_b as expected */
static void
s2_klog_not_blank(void)
{
	const char *c = getenv("UFS_CASE");
	int k = c != NULL ? atoi(c) : 0;
	uint8_t blk[4096];

	live_say("words\n");
	s2_loader(k == 2 ? "ufs_klog=2 ufs_klog_secs=600" : "ufs_klog=1 ufs_klog_secs=600");
	if (k == 0) {
		memset(blk, 0x5a, sizeof(blk));         /* (something else's, in the window's middle) */
		over_put(KLOG_BLOCK + 300, blk, false);
		hakios_ufs_init();
		CHECK(ufs_klog_part == BLOCK_MAX_PARTS && !win_sealed && logged("not blank, and not this log's"), "refused: %s", log_text);
	} else if (k == 1) {
		struct ufs_klog_header h = { .version = 1, .header_bytes = sizeof(h), .boot_id = 7, .seq = 42, .head_size = LOG_HEAD,
			                     .ring_size = LOG_RING, .head_len = 6, .ring_at = 20, .state = 1, .uptime_ms = 61000 };

		memcpy(h.magic, "IOSHKLG1", 8);
		h.crc = ufs_klog_crc(&h);
		memset(blk, 0, sizeof(blk));
		memcpy(blk, &h, sizeof(h));
		over_put(KLOG_BLOCK, blk, false);
		memset(blk, 0, sizeof(blk));
		memcpy(blk, "words\n", 6);
		over_put(KLOG_BLOCK + 1, blk, false);
		memset(blk, 0, sizeof(blk));
		memcpy(blk, "panic: the end came\n", 20);
		over_put(KLOG_BLOCK + 65, blk, false);
		hakios_ufs_init();
		CHECK(ufs_klog_prev != NULL && logged("did NOT say it ended") && logged("panic: the end came") &&
		    logged("this log's, from a run before"), "kept: %s", log_text);
		CHECK(win_sealed && ufs_klog_writing, "and the window taken again");
	} else if (k == 2) {
		hakios_ufs_init();
		lck_mtx_lock(&ufs_klog_mtx);
		ufs_klog_round(1);
		lck_mtx_unlock(&ufs_klog_mtx);
		CHECK(ufs_klog_part == BOOTB && !ufs_klog_writing && !win_sealed && native_w_n == 0 && ufs_klog_would == 2 &&
		    logged("nothing written"), "looked at only: %s", log_text);
	} else {
		page->part[BOOTB].blocks -= 1;
		hakios_ufs_init();
		CHECK(ufs_klog_part == BLOCK_MAX_PARTS && !win_sealed && logged("not the menu's 96 MiB partition"), "refused: %s", log_text);
	}
	CHECK(native_w_outside == 0, "nothing outside a window");
}

/* ufs_own=1: nothing asked of the loader at all, from the start; reads natively; writes refused without ufs_nwr=1 */
static void
s2_own(void)
{
	static uint8_t b[8 * 4096], got[8 * 4096];
	const char *c = getenv("UFS_CASE");
	int k = c != NULL ? atoi(c) : 0;

	s2_loader(k == 1 ? "ufs_own=1 ufs_nwr=1 cpus=8" : "ufs_own=1 cpus=8");
	hakios_ufs_init();
	CHECK(ufs_own_on && own_held && ufs_dsu_native && ufs_native_on && loader_returns == 0, "own: %s", log_text);
	CHECK(asked_n == 0, "nothing asked of the loader: %u", asked_n);
	CHECK(logged("its GPT, read natively (CRCs right), has all"), "the unit told: %s", log_text);
	CHECK(ufs_read(DSU_IMAGE, SEAM, got, sizeof(got)) == 0 && image_read(SEAM, b, sizeof(b)) && memcmp(got, b, sizeof(b)) == 0,
	    "darwin read natively");
	fill(b, sizeof(b), 5);
	if (k == 0) {
		CHECK(ufs_write(DSU_IMAGE, SEAM, b, sizeof(b)) == EROFS && native_w_n == 0, "a write refused");
		CHECK(!win_sealed, "no windows");
	} else {
		CHECK(ufs_write(DSU_IMAGE, SEAM, b, sizeof(b)) == 0 && native_w_n == 2 && image_is(SEAM, b, sizeof(b)), "written natively");
		native_error = EIO;
		CHECK(ufs_read(DSU_IMAGE, SEAM, got, 4096) == EIO, "a failed read: no other way");
	}
	CHECK(ufs_request(BLOCK_OP_READ, BOOT, 0, 1, buffer, NULL) == ENXIO && asked_n == 0, "the mailbox: refused");
	CHECK(ufs_native_out("the test") != 0 || list_in, "the list stays in");
	CHECK(asked_n == 0 && writes_asked == 0, "and still nothing asked of the loader");
}

/* ufs_own=1 not taken: a GPT that is not right, a partition not where the loader says, the driver not usable -- through
 * the loader if it is served, else back to it at once */
static void
s2_own_refused(void)
{
	const char *c = getenv("UFS_CASE");
	int k = c != NULL ? atoi(c) : 0;
	bool served = k == 0;

	s2_loader(served ? "ufs_own=1" : "ufs_own=1 cpus=8");
	if (k <= 1) {
		gpt_make(1);                    /* (the header's CRC wrong) */
	} else if (k == 2) {
		gpt_make(2);                    /* (super a block off) */
	} else {
		probe_ok = false;
	}
	hakios_ufs_init();
	CHECK(!ufs_own_on && !own_held && !win_sealed, "not taken: %s", log_text);
	if (served) {
		CHECK(loader_returns == 0 && logged("own: not taken") && !list_in, "through the loader: %s", log_text);
	} else {
		CHECK(loader_returns == 1 && logged("own: REFUSED"), "back to the loader: %u: %s", loader_returns, log_text);
	}
	if (k == 1) {
		CHECK(logged("its GPT header's CRC is wrong"), "why: %s", log_text);
	} else if (k == 2) {
		CHECK(logged("super: not in LUN 0's GPT"), "why: %s", log_text);
	}
}

/*
 * (core8) a check boot (ufs_native_check=1) whose check cannot run goes back to the loader at once, saying why --
 * the driver not taken, or the DSU image or the units not mapped -- and not on into a boot without writes
 */
static void
check_not_run(void)
{
	const char *c = getenv("UFS_CASE");
	int k = c != NULL ? atoi(c) : 0;

	if (k == 0) {
		loader("ufs_native=1 ufs_native_check=1 ufs_hci4=1");   /* (the driver's probe says no) */
	} else if (k == 1) {
		s2_loader("ufs_native_check=1");
		switch_in_error = EIO;                  /* (the list does not go in: the units not told) */
	} else {
		s2_loader("ufs_native_check=1");
		dsu_model[4].sector = 3000000;          /* (two extents overlap: the DSU image not mapped) */
		lp_metadata_at(3, 0);
	}
	hakios_ufs_init();
	CHECK(loader_returns >= 1 && logged("ufs_native_check=1: the check did not run") && !ufs_native_on, "back to the loader: %u: %s",
	    loader_returns, log_text);
}

/* the read asked of the loader before the probe's look at UEFI's slot 0: block 1 of the first unit it lists, one block */
static void
nudge_reads_block_1(void)
{
	const char *c = getenv("UFS_CASE");

	if (c != NULL && atoi(c) == 1) {
		s2_loader("cpus=8");
		probe_ok = false;
		hakios_ufs_init();
		CHECK(!nudge_given && asked_n == 0, "nobody serves the mailbox: no read to ask for");
		return;
	}
	s2_loader("");
	probe_ok = false;
	hakios_ufs_init();
	CHECK(nudge_given, "the probe is given it");
	asked_n = 0;
	CHECK(ufs_nudge() == 0 && asked_n == 1 && asked[0].op == BLOCK_OP_READ && asked[0].part == UNIT0 && asked[0].lba == 1 &&
	    asked[0].count == 1, "one read: part %u, block %llu, %llu blocks", asked[0].part, (unsigned long long)asked[0].lba,
	    (unsigned long long)asked[0].count);
	list_in = true;
	CHECK(ufs_nudge() == ENXIO && asked_n == 1, "none while this kernel's list is in");
}

/* c8=BITS: the same as the long names, in a few characters; the long names, given too, win; no bit of its own: nothing */
static void
s2_c8(void)
{
	const char *c = getenv("UFS_CASE");
	int k = c != NULL ? atoi(c) : 0;
	static const char *const args[] = { "!c8=12 cpus=8", "!c8=1", "!c8=64", "!c8=17 ufs_klog=0", "!c8=34 ufs_klog_secs=600" };

	s2_loader(args[k]);
	hakios_ufs_init();
	if (k == 0) {
		CHECK(ufs_hci4 && ufs_own_on && ufs_nwr_on && win_sealed && asked_n == 0, "own + native writes: %s", log_text);
	} else if (k == 1) {
		CHECK(ufs_hci4 && ufs_native_on && ufs_nw == 1 && !ufs_nwr_on && !ufs_own_on && ufs_klog == 0, "dry run: %s", log_text);
	} else if (k == 2) {
		CHECK(!ufs_hci4 && !ufs_native_on && ufs_nw == 0 && !win_sealed, "no bit of its own: nothing: %s", log_text);
	} else if (k == 3) {
		CHECK(ufs_nw == 1 && ufs_klog == 0 && ufs_klog_part == BLOCK_MAX_PARTS, "ufs_klog=0 wins over its bit: %s", log_text);
	} else {
		CHECK(ufs_nw == 2 && ufs_klog == 2 && !ufs_klog_writing && !win_sealed, "shadow, log looked at: %s", log_text);
	}
}

int
main(int argc, char **argv)
{
	static const struct { const char *name; void (*run)(void); unsigned cases; } scenarios[] = {
		{ "s2_c8", s2_c8, 5 }, { "check_not_run", check_not_run, 3 }, { "nudge_reads_block_1", nudge_reads_block_1, 2 },
		{ "dsu_through_its_extents", dsu_through_its_extents, 1 }, { "dsu_not_taken", dsu_not_taken, 6 },
		{ "s2_dry_run", s2_dry_run, 1 }, { "s2_shadow", s2_shadow, 3 }, { "s2_idle_restore", s2_idle_restore, 1 },
		{ "s2_native_writes", s2_native_writes, 2 }, { "s2_window_refuses", s2_window_refuses, 1 }, { "s2_not_taken", s2_not_taken, 1 },
		{ "s2_extents_overlap", s2_extents_overlap, 1 }, { "s2_klog", s2_klog, 1 }, { "s2_klog_not_blank", s2_klog_not_blank, 4 },
		{ "s2_own", s2_own, 2 }, { "s2_own_refused", s2_own_refused, 4 },
		{ "partitions_listed", partitions_listed, 1 }, { "reads_any_alignment", reads_any_alignment, 1 },
		{ "read_only_by_default", read_only_by_default, 1 }, { "writes_only_past_the_build", writes_only_past_the_build, 1 },
		{ "long_write", long_write, 1 }, { "writer_claims_first", writer_claims_first, 1 },
		{ "partition_must_be_the_ports", partition_must_be_the_ports, 10 }, { "loader_fails", loader_fails, 1 },
		{ "loader_goes_silent", loader_goes_silent, 1 }, { "not_while_the_list_is_in", not_while_the_list_is_in, 1 },
		{ "page_not_usable", page_not_usable, 12 }, { "closing", closing, 1 },
		{ "closing_while_a_write_is_on_its_way", closing_while_a_write_is_on_its_way, 1 }, { "a_buffer_of_one_block", a_buffer_of_one_block, 1 },
		{ "the_largest_partition", the_largest_partition, 1 }, { "saver_is_asked", saver_is_asked, 1 },
		{ "off_without_the_loader", off_without_the_loader, 1 }, { "through_its_own_driver", through_its_own_driver, 1 },
		{ "a_unit_not_known", a_unit_not_known, 1 }, { "writing_has_its_list_out", writing_has_its_list_out, 1 },
		{ "a_read_while_the_list_goes_back", a_read_while_the_list_goes_back, 1 },
		{ "read_ahead_by_its_threads", read_ahead_by_its_threads, 1 }, { "no_threads", no_threads, 1 },
		{ "a_request_that_waits", a_request_that_waits, 1 }, { "reference_names", reference_names, 1 }, { "the_writes_own_checks", the_writes_own_checks, 1 },
		{ "reads_short_of_a_block", reads_short_of_a_block, 1 }, { "reads_that_follow", reads_that_follow, 1 }, { "its_devices", its_devices, 1 },
		{ "the_report", the_report, 1 }, { "the_report_read_only", the_report_read_only, 1 }, { "one_past_the_last", one_past_the_last, 1 },
	};

	if (argc < 2) {
		/* a scenario with several cases is listed once for each: NAME:N (the driver's state is a process's) */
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
			/* whatever the scenario, the loader was never asked for a write that is not the port's */
			CHECK(wrong_writes == 0 && too_long == 0 && mapped_elsewhere == 0, "%u writes outside what the port may write, %u requests no loader could serve",
			    wrong_writes, too_long);
			fprintf(stderr, "%-30s %s\n", argv[1], failures ? "FAILED" : "ok");
			return failures ? 1 : 0;
		}
	}
	fprintf(stderr, "no scenario %s\n", argv[1]);
	return 2;
}
