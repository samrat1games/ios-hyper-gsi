/*
 * sm8850_dsp.c (popsicle, 2026-11-23): the SM8850 remote processors -- the modem's start (mpss=1 / cell=1) and, dormant
 * here, the audio DSP -- on upstream's 12377 kernel, made by Desktop/XiaomiOS/work/port-cell27.py from our iOS 16.5
 * hakios.adsp.c. Board feature "modem-sm8850". Edit the script, not this file.
 */
/*
 * The audio DSP of the POCO X5 Pro (redwood), started, and spoken to: step 1 of sound. Every
 * address below belongs to this phone, and nothing here is touched unless a boot-arg asks for it.
 *
 * The SoC's audio (LPASS: its clocks, its I2S and SoundWire, the codec's macros) does not belong
 * to the application processor. It is the audio DSP's -- a Hexagon of its own inside LPASS,
 * Android's "adsp" -- which stays in reset until somebody loads it, exactly as the Wi-Fi's does
 * (hakios.wifi.c): the phone's own signed image, adsp.mdt and adsp.b02 to adsp.b36 from
 * /vendor/firmware_mnt/image of its Android (20 MB: in the system image under /fw, or with ADSP=1 in
 * the small one, see image_file()), goes into the 64 MB reserved for it, TrustZone is
 * asked to authenticate and start it, and from there everything is conversation through the
 * shared memory: SMP2P for "up", "given up", "stopped"; GLINK for channels; QRTR on the channel
 * "IPCRTR" for the services the DSP offers. (Reading an LPASS clock register from here ends the
 * kernel with an external abort: the DSP owns that block, and talks about it only this way.)
 * What audio needs of it later -- the audio services, the codec, the speaker's path -- is for the
 * steps after this one; this file only brings the DSP up and the link with it.
 *
 * The way is the Wi-Fi DSP's, taken over from hakios.wifi.c with the audio DSP's numbers: its
 * comments say why each thing is done so. What is different is said here:
 *   - processor 2 (not 13) in the shared memory; its SMP2P items 443 (its) and 429 (ours), its
 *     last words in item 423; GLINK's three items in our partition with it
 *   - its doorbells are IPCC client 3 (LPASS): signal 0 GLINK, signal 2 SMP2P
 *   - TrustZone knows it as image 1; its memory is 0x86700000, 64 MB (dt: qcom,lpass@3700000,
 *     reserved-memory adsp@86700000), every byte of which the image takes
 *   - the always-on processor is told of it as "adsp"
 *   - the Wi-Fi DSP may be running at the same time (wifi=1): the mailbox to the always-on
 *     processor and the lock for allocating in the shared memory are the two things both use,
 *     each behind a lock both take (hakios.wifi.c); the doorbells are only counted here, and
 *     only the audio DSP's are cleared from here
 * The code is a copy, not a shared library, for now: step 1 is not to change what the Wi-Fi does.
 *
 * Boot-arg adsp_step=N performs steps 1 to N and stops; as with wifi_step, a step says what it is
 * about to touch before it touches it, and a step that does not find what it needs ends the
 * sequence. adsp=1 is all of them, on a thread beside the system's start.
 *
 *   1  reads   the shared memory: our partition with the DSP, its items, whether it has run
 *              since the phone was started (its SMP2P item is there if so), its last words
 *   2  reads   the firmware in the small image: is it whole, does it fit the reserved memory
 *   3  writes  the always-on processor's mailbox open, unless it is (the Wi-Fi may have opened it)
 *   4  asks    TrustZone to take the image's header (image 1) and where the image will be; a
 *              DSP that a kernel before this one left running is asked to stop and shut down first
 *   5  writes  the image into the DSP's memory, and reads it back
 *   6  writes  our SMP2P item (429) into the shared memory, and our two marks of GLINK to zero
 *   7  asks    RPMh for the DSP's rails, writes "adsp: on" to the always-on processor, asks
 *              TrustZone to authenticate and start the DSP, and watches for its first words
 *              (answering in our item what SMP2P has us answer)
 *   8  reads   GLINK's queues
 *   9  writes  our side of GLINK: the versions, the channel "IPCRTR" opened both ways, our intents;
 *              from here a thread of ours listens to the DSP
 *  10  talks   QRTR on that channel: hello both ways, and the services the DSP tells of, written
 *              down for adsp_listen seconds (default 3)
 *  11  talks   APR, on the channel apr_audio_svc that the DSP opens and we answer as well: whether
 *              the audio services are up, and which there are (see step_apr())
 *
 * Once everything is up with adsp=1, the sound's path takes over (hakios.sound.c, boot-arg sound=N):
 * hakios_sm8850_adsp_apr() is how it speaks to the audio services (any service, port and token; what
 * nobody waits for goes to its handler of events), and it is stopped before the DSP is.
 *
 * What is started is stopped: when the steps are over (unless adsp_keep=1, and then when the run
 * ends), and on a panic's way back to the loader. The DSP is asked first (bit 0 of our entry
 * "master-kernel"), then TrustZone shuts it down, then the always-on processor hears "adsp: off".
 * A DSP that a kernel before this one left running is found by its item and treated the same way
 * before this one is started; one that was shut down without having said it stopped is not
 * started again unless adsp_again=1 (the Wi-Fi DSP reset the phone, twice, when that was tried).
 *
 * More boot-args: adsp_new=K (steps K on have not been seen to work, and wait adsp_pause=MS after
 * each announcement, default 2200: what the loader needs to note the end of the log), adsp_wait=S
 * (how long step 7 watches for "up", default 10), adsp_keep=1, adsp_again=1, adsp_return=1 (back
 * to the loader when the steps are over).
 *
 * Nothing here writes a clock or changes a pin. One request goes to RPMh, as Linux makes it: the
 * DSP's two rails, LCX and LMX, at level 384 while it boots, given back when it says it has asked
 * for its own (see rails()).
 *
 * Addresses are from the phone's own device tree (qcom,lpass@3700000, qcom,smp2p-adsp,
 * qcom,glink/adsp, qcom,ipcc@408000, power-controller@c300000, reserved-memory), layouts from
 * Linux (see hakios.wifi.c for the files).
 */
#include <kern/clock.h>
#include <kern/kalloc.h>
#include <kern/locks.h>
#include <kern/thread.h>
#include <kern/sched_prim.h>    /* (12-07: the link's thread waits for a sender when quiet) */
#include <libkern/libkern.h>
#include <os/atomic_private.h>
#include <mach/mach_types.h>
#include <mach/vm_param.h>
#include <miscfs/devfs/devfs.h>
#include <vm/memory_types.h>
#include <pexpert/pexpert.h>
#include <sys/conf.h>
#include <sys/errno.h>
#include <sys/kauth.h>
#include <sys/stat.h>
#include <sys/systm.h>
#include <sys/uio.h>
#include <sys/vnode.h>
#include <sys/vnode_internal.h>
#include <vm/vm_kern.h>
#include <vm/vm_kern_xnu.h>          /* (12377: kmem_alloc, KMA_*) */
#include <sys/board/audio.h>
#include <sys/board/input.h>

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern vm_offset_t ml_io_map_unmappable(vm_offset_t phys_addr, vm_size_t size, unsigned int flags);
extern void ml_io_unmap(vm_offset_t addr, vm_size_t sz);
extern uint64_t kvtophys(vm_offset_t va);
extern void loader_return(void);
extern kern_return_t thread_terminate(thread_t thread);
extern vm_offset_t pe_arm_get_soc_base_phys(void);
extern dev_t mdevlookup(int devid);
extern int mdevgetkernelrange(dev_t dev, vm_offset_t *base, uint64_t *size);

/* What the Wi-Fi's DSP and this one both use (hakios.wifi.c). */
extern lck_mtx_t hakios_aop_mailbox_lock;
extern lck_mtx_t hakios_smem_alloc_lock;
extern lck_mtx_t hakios_rsc_lock;            /* RPMh's sequencer, shared with the other DSP's driver */

static LCK_GRP_DECLARE(adsp_lock_group, "hakios-adsp");

#define STEPS                   11
#define HAKIOS_SOC_BASE        0x00400000ul    /* where the loader says the phone's peripherals begin */

/*
 * The phone, by boot-arg adsp_phone (1, the default: redwood; 2: the Xiaomi 17 Pro Max, popsicle). Its numbers are
 * redwood's below unless popsicle's are set in hakios_sm8850_adsp_init() -- from popsicle's own tree: smem_region@81d00000,
 * the command database at 0x81c60000, qcom,ipcc@1106000, apps_rsc's drv-2 at 0x18920000 (its TCS registers laid
 * out as RSC v3 has them), remoteproc-adsp@03000000 with adspslpi_region@a1400000 and q6_adsp_dtb_region@a1380000.
 * What is the same on both: the always-on processor's mailbox, the shared memory's lock, processor 2 and its SMP2P
 * items, IPCC client 3, the rails' names and level, PAS 1 for the DSP.
 */
static bool popsicle;
static unsigned long smem_phys = 0x80900000UL, cmd_db_phys = 0x80860000UL;
static uint32_t adsp_memory = 0x86700000u, adsp_memory_size = 0x04000000u;
static uint32_t tcs_wait = 0x10, tcs_control = 0x14, tcs_status = 0x18, tcs_enabled = 0x1c, tcs_command = 0x30, tcs_stride = 20;

static volatile bool mpss_starting, mpss_tz_over;   /* (12377) the modem's thread is on; its TrustZone calls are over */
static uint32_t last_step, pause_ms = 2200, listen_seconds = 3;
static uint32_t step;                   /* the one being performed */
static uint32_t new_from;               /* the first of the steps that have not been seen to work: they wait */
static char last_write[96] = "nothing written";
static bool leaving;                    /* on the way back to the loader after a panic: no lock is taken, nothing sleeps */

/*
 * Every line goes to the log the loader reads from another core as well (as in hakios.wifi.c);
 * with adsp=1 only the few that say how it went (tell()), the rest to the kernel's own log.
 */
extern void loader_log_putc(char c);
extern void hakios_mpss_note(const char *line);        /* hakios.mpss.c: its ring of log lines */

static LCK_MTX_DECLARE(say_lock, &adsp_lock_group);
static bool quiet;

/* (12377) popsicle's two CS35L43 speaker amplifiers: drivers/board/cs35l43.c (16.5's hakios.cs35l43.c, ported 11-24) */
bool hakios_cs35l43_prepare(uint32_t gain);
bool hakios_cs35l43_start(int32_t volume);
void hakios_cs35l43_report(const char *when);
void hakios_cs35l43_volume(int32_t volume);
void hakios_cs35l43_earpiece(bool earpiece);                    /* (12-09 ims11, calls) */
void hakios_cs35l43_speakerphone(bool on, int32_t volume, uint32_t ear_gain);   /* (12-11 calls1c) */
bool hakios_cs35l43_start_only(int32_t volume, unsigned mask);
void hakios_cs35l43_stop(void);
void hakios_cs35l43_quiesce(void);

static void
say_line(const char *line, bool aloud)
{
	if (leaving) {
		for (const char *c = line; *c != 0; c++) {
			loader_log_putc(*c);
		}
		return;
	}
	lck_mtx_lock(&say_lock);
	if (!quiet || aloud || strncmp(line, "mpss", 4) == 0) {        /* (12377: the modem's lines always) */
		for (const char *c = line; *c != 0; c++) {
			loader_log_putc(*c);
		}
	}
	printf("%s", line);
	lck_mtx_unlock(&say_lock);
	/* (2026-11-17) the lines that say how it went also into hakios.mpss.c's ring (/dev/hakios-mpss -> persist-live\
	 * mpss-log.txt): the loader's log fills up while iOS runs and loses them */
	if (aloud) {
		hakios_mpss_note(line);
	}
}

static int say(const char *format, ...) __printflike(1, 2);
static int tell(const char *format, ...) __printflike(1, 2);

static int
say(const char *format, ...)
{
	char line[400];
	va_list list;
	int length;

	va_start(list, format);
	length = vsnprintf(line, sizeof(line), format, list);
	va_end(list);
	say_line(line, false);
	return length;
}

static int
tell(const char *format, ...)
{
	char line[400];
	va_list list;
	int length;

	va_start(list, format);
	length = vsnprintf(line, sizeof(line), format, list);
	va_end(list);
	say_line(line, true);
	return length;
}
#define printf say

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

static uint64_t
now_us(void)
{
	uint64_t nanoseconds;

	absolutetime_to_nanoseconds(mach_absolute_time(), &nanoseconds);
	return nanoseconds / 1000;
}

/* Until every write to memory so far has been carried out. */
static void
settle(void)
{
	__asm__ volatile ("dsb sy");
}

static bool
option(const char *name)
{
	/* (11-14) cell=1: mobile data as it works, in one short word (the 607-character boot-arg line): mpss=1 mpss_ipa=1
	 * mpss_ipa_query=1 mpss_ipa_after=1 modem_no_nav=1 modem_keep=1 */
	static const char *const cell_set[] = { "mpss", "mpss_ipa", "mpss_ipa_query", "mpss_ipa_after", "modem_no_nav", "modem_keep" };
	uint32_t value = 0;

	if (PE_parse_boot_argn(name, &value, sizeof(value))) {
		return value != 0;
	}
	if (PE_parse_boot_argn("cell", &value, sizeof(value)) && value != 0) {
		for (unsigned i = 0; i < sizeof(cell_set) / sizeof(cell_set[0]); i++) {
			if (strcmp(name, cell_set[i]) == 0) {
				return true;
			}
		}
	}
	return false;
}

/* ---- register access (as in hakios.wifi.c) ------------------------------------------------------- */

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

struct block {
	const char *name;
	uint32_t phys, size;
	vm_offset_t base;
};

static void
need(struct block *b)
{
	if (b->base == 0) {
		b->base = ml_io_map(b->phys, b->size);
	}
}

/* Time for the loader to note what has just been said, where it is not yet known to be harmless. */
static void
hold(void)
{
	if (step >= new_from && pause_ms && !leaving) {
		sleep_ms(pause_ms);
	}
}

static void
announce(const char *what)
{
	printf("adsp: step %u: %s\n", step, what);
	hold();
}

static uint32_t
get(struct block *b, const char *name, uint32_t offset)
{
	uint32_t value;

	need(b);
	value = rd(b->base + offset);
	printf("adsp: %u: %s %s (%#x) = %#x\n", step, b->name, name, b->phys + offset, value);
	return value;
}

static void
put(struct block *b, const char *name, uint32_t offset, uint32_t value)
{
	need(b);
	printf("adsp: %u: about to write %s %s at %#x: %#x\n", step, b->name, name, b->phys + offset, value);
	snprintf(last_write, sizeof(last_write), "step %u wrote %#x to %s %s at %#x", step, value, b->name, name, b->phys + offset);
	wr(b->base + offset, value);
}

/* ---- the shared memory (hakios.wifi.c, step 1) --------------------------------------------------- */

#define SMEM_PHYS               smem_phys       /* redwood 0x80900000, popsicle 0x81d00000 */
#define SMEM_SIZE               0x00200000u
#define SMEM_US                 0
#define SMEM_ADSP               2               /* dt: qcom,remote-pid of qcom,smp2p-adsp and qcom,glink/adsp */
#define SMEM_GLOBAL             0xfffe
#define SMEM_CANARY             0xa5a5

struct smem_table_entry {
	uint32_t offset, size, flags;
	uint16_t host0, host1;
	uint32_t cacheline, reserved[7];
};
struct smem_table {
	uint8_t magic[4];
	uint32_t version, count, reserved[5];
};
struct smem_partition {
	uint8_t magic[4];
	uint16_t host0, host1;
	uint32_t size, free_uncached, free_cached, reserved[3];
};
struct smem_entry {
	uint16_t canary, item;
	uint32_t size;
	uint16_t padding_data, padding_header;
	uint32_t reserved;
};
struct smem_item {
	uint32_t item, offset, size;
};

/*
 * The DSP's items (dt: qcom,smem of qcom,smp2p-adsp, <443 429>: the item the DSP writes first, then
 * ours -- the Wi-Fi's <617 616> are in the same order; taken the other way round, the DSP made
 * our item its own and never said "up" --, and qcom,smem-id of qcom,lpass@3700000).
 */
#define ITEM_SMP2P_OURS         429
#define ITEM_SMP2P_THEIRS       443
#define ITEM_CRASH_REASON       423

static const volatile uint8_t *smem;

static bool
smem_peek(uint64_t offset, void *to, uint32_t size)
{
	if (smem == NULL) {
		smem = (const volatile uint8_t *)ml_io_map_unmappable(SMEM_PHYS, SMEM_SIZE, VM_WIMG_WCOMB);
	}
	if (offset + size > SMEM_SIZE) {
		return false;
	}
	/*
	 * (2026-12-14, heat) four bytes a load where both sides are aligned: the shared memory is mapped uncached, every load is
	 * a trip to the DRAM, and the link's thread read the DSP's 340-byte SMP2P item a byte at a time up to a thousand times a
	 * second -- ~50 us a look, 1.3-1.6 s of CPU in 30 (cputop: link_thread, the top of kernel_task). Same bytes, a quarter
	 * of the loads; the rest a byte at a time as before.
	 */
	uint32_t i = 0;

	if (((offset | (uintptr_t)to) & 3) == 0) {
		for (; i + 4 <= size; i += 4) {
			uint32_t word = *(const volatile uint32_t *)(const volatile void *)(smem + offset + i);

			memcpy((uint8_t *)to + i, &word, sizeof(word));
		}
	}
	for (; i < size; i++) {
		((uint8_t *)to)[i] = smem[offset + i];
	}
	return true;
}

static void
smem_poke(uint32_t offset, uint32_t value)
{
	wr((vm_offset_t)smem + offset, value);
}

static uint32_t
smem_word(uint32_t offset)
{
	return rd((vm_offset_t)smem + offset);
}

static uint32_t
smem_partition(uint16_t one, uint16_t other, uint32_t *cacheline, uint32_t *size)
{
	struct smem_table table;
	struct smem_table_entry entry;
	struct smem_partition header;

	if (!smem_peek(SMEM_SIZE - 0x1000, &table, sizeof(table)) || memcmp(table.magic, "$TOC", 4) != 0 || table.version != 1 ||
	    table.count > 64) {
		return 0;
	}
	for (uint32_t i = 0; i < table.count; i++) {
		if (!smem_peek(SMEM_SIZE - 0x1000 + sizeof(table) + i * sizeof(entry), &entry, sizeof(entry)) || entry.offset == 0 ||
		    entry.size == 0) {
			continue;
		}
		if (!((entry.host0 == one && entry.host1 == other) || (entry.host0 == other && entry.host1 == one))) {
			continue;
		}
		if ((uint64_t)entry.offset + entry.size > SMEM_SIZE - 0x1000 || !smem_peek(entry.offset, &header, sizeof(header)) ||
		    memcmp(header.magic, "$PRT", 4) != 0 || header.size != entry.size) {
			return 0;
		}
		*cacheline = entry.cacheline;
		*size = entry.size;
		return entry.offset;
	}
	return 0;
}

static unsigned
smem_items(uint32_t partition, uint32_t cacheline, struct smem_item *found, unsigned max)
{
	struct smem_partition header;
	struct smem_entry entry;
	uint32_t at, step_back;
	unsigned count = 0;

	if (partition == 0 || !smem_peek(partition, &header, sizeof(header)) || header.free_uncached > header.size ||
	    header.free_cached > header.size) {
		return 0;
	}
	for (at = sizeof(header); at + sizeof(entry) <= header.free_uncached;) {
		if (!smem_peek(partition + at, &entry, sizeof(entry)) || entry.canary != SMEM_CANARY || entry.size > header.size) {
			break;
		}
		if (count < max) {
			found[count].item = entry.item;
			found[count].offset = partition + at + sizeof(entry) + entry.padding_header;
			found[count].size = entry.size - entry.padding_data;
		}
		count++;
		at += sizeof(entry) + entry.padding_header + entry.size;
	}
	if (cacheline == 0 || (cacheline & (cacheline - 1))) {
		return count;
	}
	step_back = ((uint32_t)sizeof(entry) + cacheline - 1) & ~(cacheline - 1);
	for (at = header.size - step_back; at > header.free_cached && at < header.size;) {
		if (!smem_peek(partition + at, &entry, sizeof(entry)) || entry.canary != SMEM_CANARY || entry.size > at) {
			break;
		}
		if (count < max) {
			found[count].item = entry.item;
			found[count].offset = partition + at - entry.size;
			found[count].size = entry.size - entry.padding_data;
		}
		count++;
		if (entry.size + step_back > at) {
			break;
		}
		at -= entry.size + step_back;
	}
	return count;
}

/* An item the DSP and we share: in the partition of the two, or else in the global one. Where it is; 0: nowhere. */
static uint32_t
smem_item(uint32_t item, uint32_t *size)
{
	static struct smem_item found[256];
	static const uint16_t hosts[2][2] = { { SMEM_US, SMEM_ADSP }, { SMEM_GLOBAL, SMEM_GLOBAL } };

	for (unsigned h = 0; h < 2; h++) {
		uint32_t cacheline = 0, partition_size = 0;
		uint32_t partition = smem_partition(hosts[h][0], hosts[h][1], &cacheline, &partition_size);
		unsigned count = smem_items(partition, cacheline, found, 256);

		for (unsigned i = 0; i < count && i < 256; i++) {
			if (found[i].item == item) {
				*size = found[i].size;
				return found[i].offset;
			}
		}
	}
	return 0;
}

static void
show_partition(void)
{
	static struct smem_item found[256];
	struct smem_partition header;
	uint32_t cacheline = 0, size = 0, partition = smem_partition(SMEM_US, SMEM_ADSP, &cacheline, &size);
	unsigned count;
	char line[320];

	if (partition == 0 || !smem_peek(partition, &header, sizeof(header))) {
		printf("adsp: %u: there is no partition for us and the audio DSP (0 and 2)\n", step);
		return;
	}
	count = smem_items(partition, cacheline, found, 256);
	printf("adsp: %u: the partition for us and the audio DSP (0 and 2): at %#lx, %#x bytes, of which %#x free; %u items\n", step,
	    SMEM_PHYS + partition, size, header.free_cached - header.free_uncached, count);
	for (unsigned i = 0; i < count && i < 256;) {
		int at = 0;

		for (unsigned n = 0; n < 12 && i < count && i < 256; n++, i++) {
			at += snprintf(line + at, sizeof(line) - (size_t)at, " %u (%u)", found[i].item, found[i].size);
		}
		printf("adsp: %u:   items (bytes):%s\n", step, line);
	}
}

/* ---- SMP2P ---------------------------------------------------------------------------------------- */

struct smp2p {
	uint32_t magic;
	uint32_t version;
	uint16_t local, remote, total, valid;
	uint32_t flags;
	struct {
		char name[16];
		uint32_t value;
	} entry[16];
};
#define SMP2P_MAGIC             0x504d5324
#define SMP2P_VERSION           1
#define SMP2P_RESTART_ACKS      1u
#define SMP2P_RESTART_DONE      (1u << 0)
#define SMP2P_RESTART_ACK       (1u << 1)
#define SMP2P_AT_VERSION        4
#define SMP2P_AT_PROCESSORS     8
#define SMP2P_AT_COUNTS         12
#define SMP2P_AT_FLAGS          16
#define SMP2P_AT_NAME(i)        (20 + 20 * (i))
#define SMP2P_AT_VALUE(i)       (36 + 20 * (i))

/* The bits of the DSP's entry "slave-kernel" (dt: the interrupts of qcom,lpass@3700000). */
#define DSP_FATAL               (1u << 0)
#define DSP_READY               (1u << 1)
#define DSP_HANDOVER            (1u << 2)
#define DSP_STOP_ACK            (1u << 3)
#define DSP_SHUTDOWN_ACK        (1u << 7)

/* Our entry (dt: the child "master-kernel" of qcom,smp2p-adsp; "qcom,force-stop" of qcom,lpass@3700000). */
#define OUR_ENTRY_STOP          "master-kernel"
#define DSP_STOP                (1u << 0)

static bool
dsp_words(struct smp2p *words)
{
	static uint32_t at;
	uint32_t size = 0;

	if (at == 0) {
		at = smem_item(ITEM_SMP2P_THEIRS, &size);
		if (at == 0 || size < sizeof(*words)) {
			at = 0;
			return false;
		}
	}
	return smem_peek(at, words, sizeof(*words)) && words->magic == SMP2P_MAGIC;
}

static int
smp2p_entry(const struct smp2p *words, const char *name)
{
	for (unsigned i = 0; i < words->valid && i < 16; i++) {
		if (strncmp(words->entry[i].name, name, sizeof(words->entry[i].name)) == 0) {
			return (int)i;
		}
	}
	return -1;
}

static uint32_t
dsp_state(const struct smp2p *words)
{
	int entry = smp2p_entry(words, "slave-kernel");

	return entry < 0 ? 0 : words->entry[entry].value;
}

static void
show_words(const char *prefix, const struct smp2p *words)
{
	char line[320];
	int at = 0;

	line[0] = 0;
	for (unsigned i = 0; i < words->valid && i < 16 && at < (int)sizeof(line) - 40; i++) {
		at += snprintf(line + at, sizeof(line) - (size_t)at, " %.16s = %#x;", words->entry[i].name, words->entry[i].value);
	}
	printf("adsp: %u: %s: SMP2P version %u, features %#x, from processor %u to %u, flags %#x, %u of %u entries:%s\n", step, prefix,
	    words->version & 0xff, words->version >> 8, words->local, words->remote, words->flags, words->valid, words->total, line);
}

static void
show_crash_reason(void)
{
	char text[81];
	uint32_t size = 0, at = smem_item(ITEM_CRASH_REASON, &size);

	if (at == 0 || size == 0) {
		printf("adsp: %u: item %u, the DSP's last words: not there\n", step, ITEM_CRASH_REASON);
		return;
	}
	bzero(text, sizeof(text));
	smem_peek(at, text, size < sizeof(text) - 1 ? size : sizeof(text) - 1);
	if (text[0] == 0) {
		printf("adsp: %u: item %u, the DSP's last words (%u bytes): none\n", step, ITEM_CRASH_REASON, size);
	} else {
		printf("adsp: %u: THE AUDIO DSP'S LAST WORDS (item %u, %u bytes): \"%s\"\n", step, ITEM_CRASH_REASON, size, text);
	}
}

/* ---- the doorbells, and the mailbox to the always-on processor (hakios.wifi.c, steps 2 and 7) ------ */

#define QMP_MAGIC               0x00
#define QMP_MAGIC_VALUE         0x4d41494c
#define QMP_VERSION             0x04
#define QMP_THEIR_LINK          0x0c
#define QMP_THEIR_LINK_ACK      0x10
#define QMP_THEIR_CHANNEL       0x14
#define QMP_THEIR_CHANNEL_ACK   0x18
#define QMP_OUR_LINK            0x24
#define QMP_OUR_LINK_ACK        0x28
#define QMP_OUR_CHANNEL         0x2c
#define QMP_OUR_CHANNEL_ACK     0x30
#define QMP_OUR_BOX_SIZE        0x34
#define QMP_OUR_BOX             0x38
#define QMP_UP                  0x0000ffffu
#define QMP_DOWN                0xffff0000u
#define QMP_MESSAGE             64

static struct block aoss = { "mailbox", 0x0c300000, 0x400 };

#define IPCC_SEND               0x0c
#define IPCC_RECEIVED           0x10
#define IPCC_ENABLE             0x14
#define IPCC_DISABLE            0x18
#define IPCC_CLEAR              0x1c
#define IPCC_NOBODY             0xffffffffu
#define IPCC_AOP                0u
#define IPCC_LPASS              3u              /* dt: mboxes of qcom,smp2p-adsp and qcom,glink/adsp */
#define IPCC_GLINK              0u
#define IPCC_SMP2P              2u

static struct block ipcc = { "ipcc", 0x00408000, 0x1000 };

static struct {
	uint32_t glink, smp2p, said;
	uint64_t since;
} doorbell;

/*
 * The audio DSP's rings, counted and cleared. Another's ring (the Wi-Fi DSP's, the always-on
 * processor's) is left for whoever listens for it: IPCC names the same one until it is cleared,
 * so the look ends there.
 */
static void
doorbells(void)
{
	for (unsigned i = 0; i < 8; i++) {
		uint32_t who = rd(ipcc.base + IPCC_RECEIVED);

		if (who == IPCC_NOBODY || who >> 16 != IPCC_LPASS) {
			return;
		}
		wr(ipcc.base + IPCC_CLEAR, who);
		doorbell.glink += (who & 0xffff) == IPCC_GLINK;
		doorbell.smp2p += (who & 0xffff) == IPCC_SMP2P;
		if (doorbell.said < 24) {
			uint64_t now = now_us() - doorbell.since;

			doorbell.said++;
			printf("adsp: doorbell: +%llu.%03llu ms: signal %u of the audio DSP; heard and cleared\n", now / 1000, now % 1000,
			    who & 0xffff);
		}
	}
}

static uint32_t our_box;                /* where in the message memory our mailbox is; 0: not open */

static bool
mailbox_wait(uint32_t offset, uint32_t value, uint32_t ms)
{
	for (uint32_t i = 0; i < ms * 10; i++) {
		if (rd(aoss.base + offset) == value) {
			return true;
		}
		sleep_us(100);
	}
	return rd(aoss.base + offset) == value;
}

static void
ring_aop(void)
{
	wr(ipcc.base + IPCC_SEND, IPCC_AOP << 16 | 0);
}

/* Linux's qmp_open(), as hakios.wifi.c does it; what is done already is found done. Under the mailbox's lock. */
static bool
mailbox_open(void)
{
	uint32_t box, size;

	need(&aoss);
	need(&ipcc);
	if (get(&aoss, "magic", QMP_MAGIC) != QMP_MAGIC_VALUE || get(&aoss, "version", QMP_VERSION) != 1) {
		printf("adsp: %u: not a mailbox this knows\n", step);
		return false;
	}
	box = get(&aoss, "our mailbox", QMP_OUR_BOX);
	size = get(&aoss, "our mailbox's size", QMP_OUR_BOX_SIZE);
	if (size < QMP_MESSAGE + 4 || box < 0x3c || box + size > aoss.size || (box & 3)) {
		printf("adsp: %u: our mailbox is not where a message fits\n", step);
		return false;
	}
	if (rd(aoss.base + QMP_OUR_LINK) == QMP_UP && rd(aoss.base + QMP_OUR_LINK_ACK) == QMP_UP &&
	    rd(aoss.base + QMP_OUR_CHANNEL) == QMP_UP && rd(aoss.base + QMP_THEIR_CHANNEL) == QMP_UP &&
	    rd(aoss.base + QMP_OUR_CHANNEL_ACK) == QMP_UP) {
		printf("adsp: %u: the mailbox is open already (the Wi-Fi's start, or a kernel before this one, opened it)\n", step);
		our_box = box;
		return true;
	}
	put(&aoss, "their link, seen by us", QMP_THEIR_LINK_ACK, rd(aoss.base + QMP_THEIR_LINK));
	put(&aoss, "our link", QMP_OUR_LINK, QMP_UP);
	ring_aop();
	if (!mailbox_wait(QMP_OUR_LINK_ACK, QMP_UP, 1000)) {
		printf("adsp: %u: THE ALWAYS-ON PROCESSOR DOES NOT ACKNOWLEDGE OUR LINK within a second; taken down again\n", step);
		put(&aoss, "our link", QMP_OUR_LINK, QMP_DOWN);
		ring_aop();
		return false;
	}
	put(&aoss, "our channel", QMP_OUR_CHANNEL, QMP_UP);
	ring_aop();
	if (!mailbox_wait(QMP_THEIR_CHANNEL, QMP_UP, 1000)) {
		printf("adsp: %u: THE ALWAYS-ON PROCESSOR DOES NOT OPEN ITS CHANNEL within a second; ours is taken down again\n", step);
		put(&aoss, "our channel", QMP_OUR_CHANNEL, QMP_DOWN);
		put(&aoss, "our link", QMP_OUR_LINK, QMP_DOWN);
		ring_aop();
		return false;
	}
	put(&aoss, "their channel, seen by us", QMP_THEIR_CHANNEL_ACK, QMP_UP);
	ring_aop();
	if (!mailbox_wait(QMP_OUR_CHANNEL_ACK, QMP_UP, 1000)) {
		printf("adsp: %u: THE ALWAYS-ON PROCESSOR DOES NOT ACKNOWLEDGE OUR CHANNEL within a second; taken down again\n", step);
		put(&aoss, "our channel", QMP_OUR_CHANNEL, QMP_DOWN);
		put(&aoss, "our link", QMP_OUR_LINK, QMP_DOWN);
		ring_aop();
		return false;
	}
	printf("adsp: %u: THE MAILBOX TO THE ALWAYS-ON PROCESSOR IS OPEN\n", step);
	our_box = box;
	return true;
}

/* A message to the always-on processor (Linux's qmp_send()), under the lock the Wi-Fi's start takes too. */
static bool
mailbox_send(const char *text)
{
	uint32_t words[QMP_MESSAGE / 4] = { 0 };
	bool sent = false;

	if (!leaving) {
		lck_mtx_lock(&hakios_aop_mailbox_lock);
	}
	if (our_box == 0 && (leaving || !mailbox_open())) {
		goto out;
	}
	strlcpy((char *)words, text, sizeof(words));
	printf("adsp: %u: about to tell the always-on processor \"%s\"\n", step, text);
	snprintf(last_write, sizeof(last_write), "step %u sent the always-on processor a message", step);
	if (rd(aoss.base + our_box) != 0) {
		printf("adsp: %u: our mailbox still holds a message of %u bytes: not sent\n", step, rd(aoss.base + our_box));
		goto out;
	}
	for (unsigned i = 0; i < QMP_MESSAGE / 4; i++) {
		wr(aoss.base + our_box + 4 + 4 * i, words[i]);
	}
	wr(aoss.base + our_box, QMP_MESSAGE);
	(void)rd(aoss.base + our_box);
	ring_aop();
	if (!mailbox_wait(our_box, 0, 1000)) {
		printf("adsp: %u: THE ALWAYS-ON PROCESSOR DOES NOT TAKE THE MESSAGE within a second; it is taken back\n", step);
		wr(aoss.base + our_box, 0);
		goto out;
	}
	printf("adsp: %u: the always-on processor has taken it\n", step);
	sent = true;
out:
	if (!leaving) {
		lck_mtx_unlock(&hakios_aop_mailbox_lock);
	}
	return sent;
}

/* The same mailbox for others (the Wi-Fi radio's PDC set-up, hakios.lx.c): true when the always-on processor took it. */
bool hakios_sm8850_aop_send(const char *text);

bool
hakios_sm8850_aop_send(const char *text)
{
	uint32_t phone = 1;

	/* (without adsp=1 the phone's addresses are not set yet: this one's doorbell is elsewhere -- a data abort) */
	PE_parse_boot_argn("adsp_phone", &phone, sizeof(phone));
	if (phone == 2 && ipcc.base == 0) {
		ipcc.phys = 0x01106000;
	}
	return mailbox_send(text);
}

/* ---- RPMh: the DSP's two rails, asked for while it boots ------------------------------------------------ */

/*
 * The audio DSP's logic and memories run from LPASS's own rails, LCX and LMX (dt: vdd_cx and
 * vdd_mx of qcom,lpass@3700000 are PM7325 L5 and L4 "level" regulators, RPMh resources lcx.lvl and
 * lmx.lvl), which the boot loader leaves at retention (16). Linux and Android ask for level 384
 * while the DSP boots, until it says it has asked for its own (bit 2, "proxy-unvote"); without it
 * the DSP rang once and left "SFR Init: wdog or kernel error suspected." in its last words.
 *
 * A request goes to RPMh through the application processor's sequencer (dt: rsc@18200000, DRV 2,
 * qcom,tcs-offset 0xd00, qcom,tcs-config: TCSs 0 and 1 are for requests made at once), as Linux's
 * rpmh-rsc.c writes one: the command's message id, address and value into a TCS that is idle, the
 * command enabled and marked to be waited for, the TCS put in "active" mode and triggered, and its
 * bit in the status of completions looked for. A rail asked for by level is asked by position in
 * the list of its levels that the boot loader's command database keeps (cmd-db.c), the first
 * position at or above the level wanted.
 */
#define CMD_DB_PHYS             cmd_db_phys     /* redwood 0x80860000, popsicle 0x81c60000 */
#define CMD_DB_SIZE             0x20000UL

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

static const struct cmd_db_header *cmd_db;

static struct block rsc = { "rsc", 0x18220000, 0x10000 };
#define RSC_TCS_BASE            0xd00
#define RSC_IRQ_STATUS          (RSC_TCS_BASE + 0x04)   /* a bit per TCS: done */
#define RSC_IRQ_CLEAR           (RSC_TCS_BASE + 0x08)
#define RSC_TCS(n)              (RSC_TCS_BASE + 672 * (n))      /* (only TCS 0 is used: n is 0) */
#define TCS_WAIT_FOR_DONE       tcs_wait                /* redwood's RSC v2 / popsicle's v3: 0x10 / 0x20 */
#define TCS_CONTROL             tcs_control             /* 0x14 / 0x24 */
#define TCS_STATUS              tcs_status              /* 0x18 / 0x28; not zero: idle */
#define TCS_ENABLED             tcs_enabled             /* 0x1c / 0x2c */
#define TCS_COMMAND(c)          (tcs_command + tcs_stride * (c))        /* message id, address, value, status */
#define TCS_ACTIVE_MODE         (1u << 16)
#define TCS_TRIGGER             (1u << 24)
#define MSGID_WRITE_WAITED      (8u | 1u << 8 | 1u << 16)       /* four bytes, an answer wanted, a write */
#define RPMH_TCS                0                       /* the first of the two for requests made at once */

/* The level position RPMh takes for that rail and level; -1: not found. */
static int
rail_position(const char *name, uint32_t level, uint32_t *address)
{
	char id[8] = { 0 };

	if (cmd_db == NULL) {
		cmd_db = (const struct cmd_db_header *)ml_io_map_unmappable(CMD_DB_PHYS, CMD_DB_SIZE, VM_WIMG_WCOMB);
	}
	if (!(cmd_db->magic[0] == 0xdb && cmd_db->magic[1] == 0x30 && cmd_db->magic[2] == 0x03 && cmd_db->magic[3] == 0x0c)) {
		printf("adsp: %u: the boot loader's command database is not there\n", step);
		return -1;
	}
	strlcpy(id, name, sizeof(id));
	for (unsigned s = 0; s < 8; s++) {
		const struct cmd_db_slave *slave = &cmd_db->slave[s];
		const struct cmd_db_entry *entry = (const struct cmd_db_entry *)(cmd_db->data + slave->header_offset);

		if (slave->id == 0 || slave->count > 512) {
			continue;
		}
		for (unsigned i = 0; i < slave->count; i++) {
			const uint8_t *data;
			char levels[160];
			int at;

			if (memcmp(entry[i].id, id, sizeof(id)) != 0) {
				continue;
			}
			if ((unsigned)slave->data_offset + entry[i].offset + entry[i].length > CMD_DB_SIZE - 0x1000) {
				return -1;
			}
			data = cmd_db->data + slave->data_offset + entry[i].offset;
			at = snprintf(levels, sizeof(levels), "%s at %#x, levels:", name, entry[i].address);
			for (unsigned l = 0; l < entry[i].length / 2u && l < 16; l++) {
				unsigned value = data[2 * l] | data[2 * l + 1] << 8;

				if (l > 0 && value == 0) {
					break;
				}
				at += snprintf(levels + at, sizeof(levels) - (size_t)at, " %u", value);
			}
			printf("adsp: %u: RPMh has %s\n", step, levels);
			for (unsigned l = 0; l < entry[i].length / 2u && l < 16; l++) {
				if ((uint32_t)(data[2 * l] | data[2 * l + 1] << 8) >= level) {
					*address = entry[i].address;
					return (int)l;
				}
			}
			return -1;
		}
	}
	printf("adsp: %u: RPMh has no \"%s\"\n", step, name);
	return -1;
}

/* The two rails at that level (Linux's proxy request), or given back (level 0). True: RPMh has said done. */
static bool rails_named2(const char *one, uint32_t level_one, const char *other, uint32_t level_other);
#define rails_named(one, other, level) rails_named2(one, level, other, level)

static bool
rails(uint32_t level)
{
	return rails_named("lcx.lvl", "lmx.lvl", level);
}

/* two RPMh level resources (the audio DSP's lcx.lvl and lmx.lvl, the modem's cx.lvl and mss.lvl) at that level */
static bool
rails_named2(const char *one, uint32_t level_one, const char *other, uint32_t level_other)
{
	const char *const names[2] = { one, other };
	const uint32_t levels[2] = { level_one, level_other };
	uint32_t level = level_one;
	uint32_t addresses[2] = { 0, 0 }, values[2] = { 0, 0 }, done = 0;
	uint64_t began;

	for (unsigned r = 0; r < 2; r++) {
		int position = levels[r] == 0 ? 0 : rail_position(names[r], levels[r], &addresses[r]);

		if (levels[r] == 0) {
			rail_position(names[r], 0, &addresses[r]);
		}
		if (position < 0 || addresses[r] == 0) {
			printf("adsp: %u: no position for %s at level %u: the rails are not asked\n", step, names[r], levels[r]);
			return false;
		}
		values[r] = (uint32_t)position;
	}
	need(&rsc);
	lck_mtx_lock(&hakios_rsc_lock);
	/* (the boot loader leaves the trigger set after its last request, done: idle is what the status says) */
	if (rd(rsc.base + RSC_TCS(RPMH_TCS) + TCS_STATUS) == 0) {
		printf("adsp: %u: TCS %u of the sequencer is busy (status %#x, control %#x): the rails are not asked\n", step, RPMH_TCS,
		    rd(rsc.base + RSC_TCS(RPMH_TCS) + TCS_STATUS), rd(rsc.base + RSC_TCS(RPMH_TCS) + TCS_CONTROL));
		lck_mtx_unlock(&hakios_rsc_lock);
		return false;
	}
	printf("adsp: %u: about to ask RPMh, through TCS %u, for %s (%#x) = %u and %s (%#x) = %u (level %u%s)\n", step,
	    RPMH_TCS, names[0], addresses[0], values[0], names[1], addresses[1], values[1], level, level == 0 ? ": given back" : "");
	snprintf(last_write, sizeof(last_write), "step %u asked RPMh for the audio DSP's rails at level %u", step, level);
	hold();
	wr(rsc.base + RSC_IRQ_CLEAR, 1u << RPMH_TCS);
	for (unsigned r = 0; r < 2; r++) {
		wr(rsc.base + RSC_TCS(RPMH_TCS) + TCS_COMMAND(r), MSGID_WRITE_WAITED);
		wr(rsc.base + RSC_TCS(RPMH_TCS) + TCS_COMMAND(r) + 4, addresses[r]);
		wr(rsc.base + RSC_TCS(RPMH_TCS) + TCS_COMMAND(r) + 8, values[r]);
	}
	wr(rsc.base + RSC_TCS(RPMH_TCS) + TCS_WAIT_FOR_DONE, 3);
	wr(rsc.base + RSC_TCS(RPMH_TCS) + TCS_ENABLED, 3);
	settle();
	wr(rsc.base + RSC_TCS(RPMH_TCS) + TCS_CONTROL, rd(rsc.base + RSC_TCS(RPMH_TCS) + TCS_CONTROL) & ~TCS_TRIGGER);
	wr(rsc.base + RSC_TCS(RPMH_TCS) + TCS_CONTROL, rd(rsc.base + RSC_TCS(RPMH_TCS) + TCS_CONTROL) | TCS_ACTIVE_MODE);
	wr(rsc.base + RSC_TCS(RPMH_TCS) + TCS_CONTROL, rd(rsc.base + RSC_TCS(RPMH_TCS) + TCS_CONTROL) | TCS_TRIGGER);
	began = now_us();
	while (now_us() - began < 100000) {
		done = rd(rsc.base + RSC_IRQ_STATUS) & (1u << RPMH_TCS);
		if (done) {
			break;
		}
		sleep_us(50);
	}
	printf("adsp: %u: RPMh %s after %llu us; the commands' status %#x %#x, the TCS's %#x\n", step, done ? "HAS DONE IT" :
	    "HAS NOT SAID DONE", now_us() - began, rd(rsc.base + RSC_TCS(RPMH_TCS) + TCS_COMMAND(0) + 12),
	    rd(rsc.base + RSC_TCS(RPMH_TCS) + TCS_COMMAND(1) + 12), rd(rsc.base + RSC_TCS(RPMH_TCS) + TCS_STATUS));
	wr(rsc.base + RSC_IRQ_CLEAR, 1u << RPMH_TCS);
	wr(rsc.base + RSC_TCS(RPMH_TCS) + TCS_CONTROL, rd(rsc.base + RSC_TCS(RPMH_TCS) + TCS_CONTROL) & ~(TCS_TRIGGER | TCS_ACTIVE_MODE));
	wr(rsc.base + RSC_TCS(RPMH_TCS) + TCS_ENABLED, 0);
	lck_mtx_unlock(&hakios_rsc_lock);
	return done != 0;
}

/*
 * popsicle: the ways from the DSP and from the crypto engine to memory, voted open while TrustZone authenticates the
 * image and starts the DSP -- the device tree's interconnects of remoteproc-adsp, "rproc_ddr" and "crypto_ddr", which
 * Qualcomm's kernel votes (mainline Linux does not). By Linux's kaanapali interconnect tables: crypto -> DDR is
 * qxm_crypto (BCM CE0: the crypto engine's own clock) -> SN2 -> SN0 -> SH1 (an on/off one, bit 0) -> SH0 -> ebi (MC0;
 * ACV, bit 3); LPASS -> DDR is LP0 -> SH0 -> ebi. Each BCM's command: commit (bit 30), valid (29), x << 14 | y.
 * (2026-10-31: the DSP's device tree, 176 KB, authenticated fine without them; the DSP's own image, 85 MB, reset the
 * phone -- the engine hashes the image out of memory.)
 */
static uint32_t
cmd_db_address(const char *name)
{
	char id[8] = { 0 };

	if (cmd_db == NULL) {
		cmd_db = (const struct cmd_db_header *)ml_io_map_unmappable(CMD_DB_PHYS, CMD_DB_SIZE, VM_WIMG_WCOMB);
	}
	strlcpy(id, name, sizeof(id));
	for (unsigned s = 0; s < 8; s++) {
		const struct cmd_db_slave *slave = &cmd_db->slave[s];
		const struct cmd_db_entry *entry = (const struct cmd_db_entry *)(cmd_db->data + slave->header_offset);

		if (slave->id == 0 || slave->count > 512) {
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

/* (2026-11-14) one BCM vote of a list: bcms() below, and the IPA's clock (mpss_ipa=1) */
struct bcm_vote {
	const char *name;
	uint32_t x, y;
};

static bool bcm_votes(const struct bcm_vote *votes, unsigned count, bool on);

static bool
bcms(bool on)
{
	static const struct bcm_vote votes[] = {
		{ "CE0", 0x400, 0x400 }, { "SN2", 0x400, 0x400 }, { "SN0", 0x400, 0x400 }, { "SH1", 1, 1 }, { "LP0", 0x400, 0x400 },
		{ "SH0", 0x400, 0x400 }, { "MC0", 0x400, 0x400 }, { "ACV", 8, 8 },
	};

	return bcm_votes(votes, sizeof(votes) / sizeof(votes[0]), on);
}

static bool
bcm_votes(const struct bcm_vote *votes, unsigned count, bool on)
{
	uint32_t addresses[8], values[8], n = 0, done = 0;
	uint64_t began;

	for (unsigned i = 0; i < count && n < 8; i++) {
		uint32_t address = cmd_db_address(votes[i].name);

		if (address == 0) {
			printf("adsp: %u: RPMh has no BCM %s\n", step, votes[i].name);
			continue;
		}
		addresses[n] = address;
		values[n] = 1u << 30 | 1u << 29 | (on ? (votes[i].x & 0x3fff) << 14 | (votes[i].y & 0x3fff) : 0);
		printf("adsp: %u: BCM %s at %#x <- %#x\n", step, votes[i].name, address, values[n]);
		n++;
	}
	need(&rsc);
	lck_mtx_lock(&hakios_rsc_lock);
	if (rd(rsc.base + RSC_TCS(RPMH_TCS) + TCS_STATUS) == 0) {
		printf("adsp: %u: TCS %u of the sequencer is busy: the BCMs are not asked\n", step, RPMH_TCS);
		lck_mtx_unlock(&hakios_rsc_lock);
		return false;
	}
	snprintf(last_write, sizeof(last_write), "step %u voted the DSP's and the crypto engine's ways to memory %s", step,
	    on ? "open" : "closed");
	wr(rsc.base + RSC_IRQ_CLEAR, 1u << RPMH_TCS);
	for (unsigned c = 0; c < n; c++) {
		wr(rsc.base + RSC_TCS(RPMH_TCS) + TCS_COMMAND(c), MSGID_WRITE_WAITED);
		wr(rsc.base + RSC_TCS(RPMH_TCS) + TCS_COMMAND(c) + 4, addresses[c]);
		wr(rsc.base + RSC_TCS(RPMH_TCS) + TCS_COMMAND(c) + 8, values[c]);
	}
	wr(rsc.base + RSC_TCS(RPMH_TCS) + TCS_WAIT_FOR_DONE, (1u << n) - 1);
	wr(rsc.base + RSC_TCS(RPMH_TCS) + TCS_ENABLED, (1u << n) - 1);
	settle();
	wr(rsc.base + RSC_TCS(RPMH_TCS) + TCS_CONTROL, rd(rsc.base + RSC_TCS(RPMH_TCS) + TCS_CONTROL) & ~TCS_TRIGGER);
	wr(rsc.base + RSC_TCS(RPMH_TCS) + TCS_CONTROL, rd(rsc.base + RSC_TCS(RPMH_TCS) + TCS_CONTROL) | TCS_ACTIVE_MODE);
	wr(rsc.base + RSC_TCS(RPMH_TCS) + TCS_CONTROL, rd(rsc.base + RSC_TCS(RPMH_TCS) + TCS_CONTROL) | TCS_TRIGGER);
	began = now_us();
	while (now_us() - began < 100000) {
		done = rd(rsc.base + RSC_IRQ_STATUS) & (1u << RPMH_TCS);
		if (done) {
			break;
		}
		sleep_us(50);
	}
	printf("adsp: %u: RPMh %s the ways to memory (%s) after %llu us\n", step, done ? "HAS VOTED" : "HAS NOT SAID DONE FOR",
	    on ? "open" : "closed", now_us() - began);
	wr(rsc.base + RSC_IRQ_CLEAR, 1u << RPMH_TCS);
	wr(rsc.base + RSC_TCS(RPMH_TCS) + TCS_CONTROL, rd(rsc.base + RSC_TCS(RPMH_TCS) + TCS_CONTROL) & ~(TCS_TRIGGER | TCS_ACTIVE_MODE));
	wr(rsc.base + RSC_TCS(RPMH_TCS) + TCS_ENABLED, 0);
	lck_mtx_unlock(&hakios_rsc_lock);
	return done != 0;
}

/* ---- step 1: the shared memory --------------------------------------------------------------------- */

static bool
step_survey(void)
{
	struct smp2p words;
	uint32_t size = 0;

	announce("read our partition with the audio DSP in the shared memory (0x80900000), and its items");
	show_partition();
	if (dsp_words(&words)) {
		show_words("the DSP's item (443) is there: it has run since the phone was started", &words);
	} else {
		printf("adsp: %u: the DSP's SMP2P item (443) is not there: it has not run since the phone was started\n", step);
	}
	printf("adsp: %u: our SMP2P item (429): %s; GLINK's descriptor (478): %s, our queue (479): %s, the DSP's (480): %s\n", step,
	    smem_item(ITEM_SMP2P_OURS, &size) ? "there" : "not there", smem_item(478, &size) ? "there" : "NOT THERE",
	    smem_item(479, &size) ? "there" : "NOT THERE", smem_item(480, &size) ? "there" : "not there (the DSP makes it)");
	show_crash_reason();
	need(&ipcc);
	printf("adsp: %u: the doorbells say %#x\n", step, rd(ipcc.base + IPCC_RECEIVED));
	return smem_partition(SMEM_US, SMEM_ADSP, &size, &size) != 0;
}

/* ---- step 2: the firmware -------------------------------------------------------------------------- */

#define ADSP_MEMORY             adsp_memory     /* redwood: reserved-memory adsp@86700000; popsicle: adspslpi_region@a1400000 */
#define ADSP_MEMORY_SIZE        adsp_memory_size        /* 64 MB; 0x5580000 */
#define PAS_ADSP                1               /* dt: qcom,pas-id */


/*
 * A file of /fw on the root file system, read whole into memory of ours: the system image, where
 * userland/build.sh puts fw-audio/ when it makes that image. It is compressed there, which the file
 * system undoes and the reading of the small image's memory below does not; and it is there only
 * once the root is mounted, so only adsp=1, which waits for that on its own thread, finds it so.
 */
static const uint8_t *
root_file(const char *name, uint64_t *size)
{
	char path[64];
	vfs_context_t context = vfs_context_kernel();
	vnode_t vnode = NULLVP;
	struct vnode_attr attributes;
	uint8_t *data;
	int left = 0, error;

	if (rootvnode == NULLVP) {
		return NULL;
	}
	snprintf(path, sizeof(path), "/fw/%s", name);
	if (vnode_lookup(path, 0, &vnode, context) != 0) {
		return NULL;
	}
	VATTR_INIT(&attributes);
	VATTR_WANTED(&attributes, va_data_size);
	if (vnode_getattr(vnode, &attributes, context) != 0 || attributes.va_data_size == 0 ||
	    attributes.va_data_size > ADSP_MEMORY_SIZE) {
		vnode_put(vnode);
		return NULL;
	}
	data = kalloc_data(attributes.va_data_size, Z_WAITOK);
	if (data == NULL) {
		vnode_put(vnode);
		return NULL;
	}
	error = vn_rdwr(UIO_READ, vnode, (caddr_t)data, (int)attributes.va_data_size, 0, UIO_SYSSPACE, 0,
	    vfs_context_ucred(context), &left, vfs_context_proc(context));
	vnode_put(vnode);
	if (error != 0 || left != 0) {
		printf("adsp: %u: %s: read error %d, %d bytes left\n", step, path, error, left);
		kfree_data(data, attributes.va_data_size);
		return NULL;
	}
	*size = attributes.va_data_size;
	return data;
}

static bool from_root;                  /* the image is in memory of ours (root_file()), to be given back once written */

/* For the sound (hakios.sound.c): a file of /fw on the root, read whole into memory of ours, and given back. */
const uint8_t *
hakios_sm8850_adsp_fw_file(const char *name, uint64_t *size)
{
	return root_file(name, size);
}

void
hakios_sm8850_adsp_fw_free(const uint8_t *data, uint64_t size)
{
	uint8_t *ours = __DECONST(uint8_t *, data);

	kfree_data(ours, size);
}

/* A file of fw/ in the small image (ADSP=1 userland/build.sh puts fw-audio/ there), else of /fw on the root (above). */
extern const uint8_t *hakios_image_file(const char *dir, const char *name, uint64_t *size, int *disk_out);
static const uint8_t *
image_file(const char *name, uint64_t *size)
{
	{
		const uint8_t *data = hakios_image_file("fw", name, size, NULL);  /* (hakios.image.c) */

		if (data != NULL) {
			return data;
		}
	}
	{
		const uint8_t *data = root_file(name, size);

		if (data != NULL) {
			from_root = true;
			return data;
		}
	}
	printf("adsp: %u: no fw/%s in the small image nor on the root: put the phone's /vendor/firmware_mnt/image/%s into "
	    "fw-audio/ and run SYSTEM=1 userland/build.sh (or ADSP=1, for the small image)\n", step, name, name);
	return NULL;
}

/*
 * (popsicle 2026-11-27) With the system volume on the storage (root_apfs=) the root is the loader's 4 MB boot image, which
 * has no /fw, from the kernel's start until init has moved to the volume: a look then finds nothing ("modem_dtb: not
 * found", THE MODEM WAS NOT STARTED). Wait for the file itself, two minutes at most, as mpss.c's wait_for_image does.
 */
static void
wait_for_fw(const char *name)
{
	vfs_context_t context = vfs_context_kernel();
	char path[64];
	uint64_t size;

	snprintf(path, sizeof(path), "/fw/%s", name);
	for (unsigned waited = 0; waited < 600; waited++) {
		vnode_t vnode = NULLVP;

		if (hakios_image_file("fw", name, &size, NULL) != NULL) {
			return;
		}
		if (rootvnode != NULLVP && vnode_lookup(path, 0, &vnode, context) == 0) {
			vnode_put(vnode);
			if (waited != 0) {
				printf("hakios: %s there after %u ms (the root on the storage)\n", path, waited * 200);
			}
			return;
		}
		sleep_ms(200);
	}
	printf("hakios: %s NOT there after 2 minutes\n", path);
}


#define MDT_HASH(flags)         (((flags) >> 24 & 7) == 2)
#define MAX_SEGMENTS            64      /* redwood's image has 37, popsicle's 50 (adsp.b00 to adsp.b49) */

struct elf_segment {
	uint32_t type, offset, vaddr, paddr, file_size, memory_size, flags, align;
};

/*
 * An image as TrustZone takes it: its header (with the hashes), and its segments where they go in its memory. Two on
 * popsicle: the DSP's own (PAS 1, "adsp") and before it its device tree's (PAS 0x24, "adsp_dtb", in
 * q6_adsp_dtb_region@a1380000, 512 KB) -- Linux's qcom_q6v5_pas loads, and starts, the second first.
 */
struct mdt_image {
	const char *stem;                       /* "adsp": fw/adsp.mdt, fw/adsp.b00... */
	uint32_t pas, memory, memory_size;      /* TrustZone's number for it, and where it goes */
	const uint8_t *header;
	uint64_t header_size;
	struct {
		uint32_t at;
		uint32_t file_size, memory_size;
		const uint8_t *file;
	} segment[MAX_SEGMENTS];
	unsigned segments;
	uint32_t size;
	uint32_t pause;                         /* (mpss_one_image: boot-arg mpss_pause) */
};
static struct mdt_image image, dtb_image;

#define PAS_ADSP_DTB            0x24            /* Linux's dtb_pas_id for the audio DSP since SM8550 */
#define DTB_MEMORY              0xa1380000u     /* popsicle: q6_adsp_dtb_region@a1380000 */
#define DTB_MEMORY_SIZE         0x80000u

/* The image's files given back, if they were read into memory of ours. */
static void
image_forget_one(struct mdt_image *im)
{
	const char *stem = im->stem;
	uint32_t pas = im->pas, memory = im->memory, memory_size = im->memory_size;

	if (from_root) {
		if (im->header != NULL) {
			void *data = (void *)(uintptr_t)im->header;

			kfree_data(data, im->header_size);
		}
		for (unsigned s = 0; s < im->segments; s++) {
			if (im->segment[s].file != NULL) {
				void *data = (void *)(uintptr_t)im->segment[s].file;

				kfree_data(data, im->segment[s].file_size);
			}
		}
	}
	bzero(im, sizeof(*im));
	im->stem = stem;
	im->pas = pas;
	im->memory = memory;
	im->memory_size = memory_size;
}

static void
image_forget(void)
{
	image_forget_one(&image);
	image_forget_one(&dtb_image);
	from_root = false;
}

static bool mdt_load(struct mdt_image *im);
static bool pas_take(struct mdt_image *im);

static bool
step_firmware(void)
{
	announce("find the audio DSP's image in the small image or on the root, and check it against its own header");
	image_forget();
	image.stem = "adsp";
	image.pas = PAS_ADSP;
	image.memory = ADSP_MEMORY;
	image.memory_size = ADSP_MEMORY_SIZE;
	dtb_image.stem = NULL;
	if (popsicle) {
		dtb_image.stem = "adsp_dtb";
		dtb_image.pas = PAS_ADSP_DTB;
		dtb_image.memory = DTB_MEMORY;
		dtb_image.memory_size = DTB_MEMORY_SIZE;
		if (!mdt_load(&dtb_image)) {
			image_forget();
			return false;
		}
	}
	if (!mdt_load(&image)) {
		image_forget();
		return false;
	}
	return true;
}

static bool
mdt_load(struct mdt_image *im)
{
	struct elf_segment segment;
	const uint8_t *header;
	uint64_t size = 0, files = 0;
	uint32_t count, hashes = 0, lowest = ~0u, highest = 0;
	char header_name[24];

	snprintf(header_name, sizeof(header_name), "%s.mdt", im->stem);
	im->segments = 0;
	header = image_file(header_name, &size);
	if (header == NULL) {
		return false;
	}
	im->header = header;
	im->header_size = size;
	count = size >= 52 + 2 * 32 ? header[44] | header[45] << 8 : 0;
	if (memcmp(header, "\177ELF\1", 5) != 0 || count < 3 || count > MAX_SEGMENTS || 52 + 32 * count > size || size > PAGE_SIZE) {
		printf("adsp: %u: fw/%s is not such a header (%02x %02x %02x %02x, %u segments, %llu bytes)\n", step, header_name,
		    header[0], header[1], header[2], header[3], count, size);
		goto fail;
	}
	/*
	 * Where the image was linked: the DSP's memory itself (redwood), or anywhere, when its segments say they may be
	 * moved (bit 27 of their flags, "relocatable": popsicle's are, linked at 0x9f300000 for a region at 0xa1400000).
	 * Then every segment goes where it is from the lowest of them, into the DSP's memory, and TrustZone hears where
	 * that is (step 4: SCM_PAS_MEM_SETUP), as Linux's qcom_mdt_pas_init has it.
	 */
	uint32_t link = im->memory;
	bool relocatable = false;

	for (uint32_t i = 0; i < count; i++) {
		memcpy(&segment, header + 52 + 32 * i, sizeof(segment));
		if (segment.type == 1 && !MDT_HASH(segment.flags) && segment.memory_size != 0 && (segment.flags >> 27 & 1)) {
			link = relocatable ? MIN(link, segment.paddr) : segment.paddr;
			relocatable = true;
		}
	}
	if (relocatable) {
		printf("adsp: %u: the image may be moved: linked at %#x, loaded at %#x\n", step, link, im->memory);
	}
	for (uint32_t i = 0; i < count; i++) {
		char name[24];

		memcpy(&segment, header + 52 + 32 * i, sizeof(segment));
		if (MDT_HASH(segment.flags)) {
			hashes = segment.file_size;
		}
		if (segment.type != 1 || MDT_HASH(segment.flags) || segment.memory_size == 0) {
			continue;
		}
		if (segment.paddr < link || segment.file_size > segment.memory_size ||
		    (uint64_t)segment.paddr - link + segment.memory_size > (uint64_t)im->memory_size) {
			printf("adsp: %u: segment %u (%#x, %#x bytes) is not within the DSP's memory\n", step, i, segment.paddr,
			    segment.memory_size);
			goto fail;
		}
		im->segment[im->segments].at = segment.paddr - link;
		im->segment[im->segments].file_size = segment.file_size;
		im->segment[im->segments].memory_size = segment.memory_size;
		im->segment[im->segments].file = NULL;
		if (segment.file_size != 0) {
			uint64_t file_size = 0;

			snprintf(name, sizeof(name), "%s.b%02u", im->stem, i);
			im->segment[im->segments].file = image_file(name, &file_size);
			if (im->segment[im->segments].file == NULL) {
				goto fail;
			}
			if (file_size != segment.file_size) {
				printf("adsp: %u: fw/%s has %llu bytes, the header says %u\n", step, name, file_size, segment.file_size);
				im->segments++;               /* (for its file to be given back) */
				goto fail;
			}
			files += file_size;
		}
		lowest = segment.paddr < lowest ? segment.paddr : lowest;
		highest = segment.paddr + segment.memory_size > highest ? segment.paddr + segment.memory_size : highest;
		im->segments++;
	}
	if (im->segments == 0 || lowest != link || 52 + 32 * count + (uint64_t)hashes != size) {
		printf("adsp: %u: not what TrustZone takes: %u segments to load, the lowest at %#x; the header file has %llu bytes, "
		    "the header %u and the hashes %u\n", step, im->segments, lowest, size, 52 + 32 * count, hashes);
		goto fail;
	}
	im->header = header;
	im->header_size = size;
	im->size = ((highest + 0xfff) & ~0xfffu) - link;
	printf("adsp: %u: the image is whole (%s): a header of %llu bytes (%u of hashes), %u segments, %llu bytes of files, %#x "
	    "bytes of the DSP's %#x from %#x\n", step, from_root ? "from /fw on the root" : "from the small image", size, hashes,
	    im->segments, files, im->size, im->memory_size, im->memory);
	return true;
fail:
	image_forget_one(im);
	return false;
}

/* ---- step 3: the mailbox --------------------------------------------------------------------------- */

static bool
step_mailbox(void)
{
	bool open;

	announce("open the mailbox to the always-on processor, unless it is open: words of its message memory, and its doorbell");
	lck_mtx_lock(&hakios_aop_mailbox_lock);
	open = mailbox_open();
	lck_mtx_unlock(&hakios_aop_mailbox_lock);
	return open;
}

/* ---- TrustZone, and stopping the DSP --------------------------------------------------------------- */

#define SCM_64                  (1ull << 30)
#define SCM_SIP                 (2ull << 24)
#define SCM_CALL(service, command) ((uint64_t)(service) << 8 | (command))
#define SCM_PAS_INIT_IMAGE      SCM_CALL(2, 1)
#define SCM_PAS_MEM_SETUP       SCM_CALL(2, 2)
#define SCM_PAS_AUTH_AND_RESET  SCM_CALL(2, 5)
#define SCM_PAS_SHUTDOWN        SCM_CALL(2, 6)
#define SCM_ONE_VALUE           1
#define SCM_THREE_VALUES        3
#define SCM_VALUE_AND_BUFFER    (2 | 2 << 6)
#define SCM_INTERRUPTED         1

static LCK_MTX_DECLARE(dsp_lock, &adsp_lock_group);     /* the DSP being started or stopped */
static bool rails_asked;                /* our request for its rails stands (until it asks for its own, or is shut down) */
static bool dsp_started;
static bool stopped_by_its_word;
static uint32_t our_item;
static bool smp2p_agreed, smp2p_restart_acks, smp2p_restart_acked;

static uint64_t scm_x5;                 /* (a fifth argument, for the calls that take one: assign_mem) */

static int32_t scm_unlocked(const char *what, uint64_t function, uint64_t arguments, uint64_t first, uint64_t second, uint64_t third, uint64_t *answer);
extern void hakios_scm_serialize(bool enter);         /* (12377) mpss.c: one TrustZone call at a time */
static int32_t
scm(const char *what, uint64_t function, uint64_t arguments, uint64_t first, uint64_t second, uint64_t third, uint64_t *answer)
{
	int32_t r;

	hakios_scm_serialize(true);
	r = scm_unlocked(what, function, arguments, first, second, third, answer);
	hakios_scm_serialize(false);
	return r;
}

static int32_t
scm_unlocked(const char *what, uint64_t function, uint64_t arguments, uint64_t first, uint64_t second, uint64_t third, uint64_t *answer)
{
	uint64_t session = 0;

	function |= SCM_64 | SCM_SIP;
	printf("adsp: %u: about to ask TrustZone %s: smc %#llx, arguments %#llx, %#llx, %#llx\n", step, what, function, first,
	    second, third);
	snprintf(last_write, sizeof(last_write), "step %u asked TrustZone %#llx(%#llx, %#llx)", step, function, first, second);
	uint64_t scm_began = now_us();
	unsigned resumed = 0;

	for (int i = 0; i == 0 || now_us() - scm_began < 30000000ull; i++) {
		register uint64_t x0 __asm__("x0") = i == 0 ? function : SCM_INTERRUPTED;
		register uint64_t x1 __asm__("x1") = arguments;
		register uint64_t x2 __asm__("x2") = first;
		register uint64_t x3 __asm__("x3") = second;
		register uint64_t x4 __asm__("x4") = third;
		register uint64_t x5 __asm__("x5") = scm_x5;
		register uint64_t x6 __asm__("x6") = session;
		register uint64_t x7 __asm__("x7") = 0;

		__asm__ volatile ("smc #0" : "+r" (x0), "+r" (x1), "+r" (x2), "+r" (x3), "+r" (x4), "+r" (x5), "+r" (x6),
		    "+r" (x7) : : "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", "memory");
		resumed += i > 0;
		session = x6;
		if (x0 != SCM_INTERRUPTED) {
			if (resumed) {
				printf("adsp: %u: (the call was interrupted and resumed %u times, %llu ms)\n", step, resumed,
				    (now_us() - scm_began) / 1000);
			}
			printf("adsp: %u: TrustZone returns %d, answer %#llx\n", step, (int32_t)x0, x1);
			*answer = x1;
			return (int32_t)x0;
		}
	}
	printf("adsp: %u: TrustZone keeps saying the call was interrupted (%u times in %llu ms)\n", step, resumed,
	    (now_us() - scm_began) / 1000);
	return -1;
}

static uint32_t
our_item_find(void)
{
	uint32_t size = 0, at = smem_item(ITEM_SMP2P_OURS, &size);

	return at != 0 && size >= sizeof(struct smp2p) ? at : 0;
}

/* What Linux does when the DSP rings for SMP2P: agree on the features once, and answer a restart. */
static void
dsp_listen(const struct smp2p *theirs)
{
	struct smp2p ours;

	if (our_item == 0 || !smem_peek(our_item, &ours, sizeof(ours)) || ours.magic != SMP2P_MAGIC) {
		return;
	}
	if (!smp2p_agreed) {
		uint32_t features = (ours.version >> 8) & (theirs->version >> 8);

		if ((theirs->version & 0xff) != (ours.version & 0xff)) {
			return;
		}
		if (features != ours.version >> 8) {
			smem_poke(our_item + SMP2P_AT_VERSION, features << 8 | (ours.version & 0xff));
		}
		smp2p_restart_acks = features & SMP2P_RESTART_ACKS;
		smp2p_agreed = true;
		printf("adsp: %u: the DSP and we agree on SMP2P: version %u, features %#x\n", step, ours.version & 0xff, features);
	}
	if (smp2p_restart_acks && ((theirs->flags & SMP2P_RESTART_DONE) != 0) != smp2p_restart_acked) {
		smp2p_restart_acked = !smp2p_restart_acked;
		printf("adsp: %u: the DSP's flags say it has restarted (%#x): answered in our flags (bit 1 = %u), and its SMP2P doorbell\n",
		    step, theirs->flags, smp2p_restart_acked);
		smem_poke(our_item + SMP2P_AT_FLAGS, (ours.flags & ~SMP2P_RESTART_ACK) | (smp2p_restart_acked ? SMP2P_RESTART_ACK : 0));
		settle();
		wr(ipcc.base + IPCC_SEND, IPCC_LPASS << 16 | IPCC_SMP2P);
	}
}

/* Linux's qcom_q6v5_request_stop(): our bit "stop", the DSP's "stop ack" waited for, our bit taken back. */
static bool
dsp_ask_to_stop(uint32_t bound_ms)
{
	struct smp2p ours, theirs;
	uint32_t at = our_item_find(), state, value_at;
	uint64_t asked, now;
	int entry = -1;

	if (at == 0 || !smem_peek(at, &ours, sizeof(ours)) || ours.magic != SMP2P_MAGIC || (ours.version & 0xff) != SMP2P_VERSION ||
	    (entry = smp2p_entry(&ours, OUR_ENTRY_STOP)) < 0) {
		printf("adsp: %u: the DSP is not asked to stop first: there is no SMP2P item of ours to ask it with\n", step);
		return false;
	}
	if (!dsp_words(&theirs) || smp2p_entry(&theirs, "slave-kernel") < 0) {
		printf("adsp: %u: the DSP is not asked to stop first: its item has no entry to answer in\n", step);
		return false;
	}
	state = dsp_state(&theirs);
	if (state & DSP_STOP_ACK) {
		printf("adsp: %u: the DSP is not asked to stop: its entry says %#x, that it has stopped when asked before\n", step, state);
		return true;
	}
	if (!(state & DSP_READY) || (state & DSP_FATAL)) {
		printf("adsp: %u: the DSP is not asked to stop first: its entry says %#x, not \"up\"\n", step, state);
		return false;
	}
	need(&ipcc);
	value_at = at + SMP2P_AT_VALUE((uint32_t)entry);
	printf("adsp: %u: about to ask the DSP to stop: bit 0 of our entry \"%s\" at %#lx, and its SMP2P doorbell\n", step,
	    OUR_ENTRY_STOP, SMEM_PHYS + value_at);
	snprintf(last_write, sizeof(last_write), "step %u asked the audio DSP to stop", step);
	smem_poke(value_at, ours.entry[entry].value | DSP_STOP);
	settle();
	wr(ipcc.base + IPCC_SEND, IPCC_LPASS << 16 | IPCC_SMP2P);
	asked = now = now_us();
	while (now - asked < bound_ms * 1000ull) {
		if (dsp_words(&theirs) && (dsp_state(&theirs) & (DSP_STOP_ACK | DSP_FATAL))) {
			break;
		}
		sleep_us(200);
		now = now_us();
	}
	state = dsp_words(&theirs) ? dsp_state(&theirs) : 0;
	printf("adsp: %u: %s after %llu.%03llu ms; its entry says %#x\n", step, state & DSP_STOP_ACK ?
	    "THE AUDIO DSP ACKNOWLEDGES THE STOP" : "THE AUDIO DSP DOES NOT ACKNOWLEDGE THE STOP", (now - asked) / 1000,
	    (now - asked) % 1000, state);
	smem_poke(value_at, ours.entry[entry].value & ~DSP_STOP);
	settle();
	wr(ipcc.base + IPCC_SEND, IPCC_LPASS << 16 | IPCC_SMP2P);
	return (state & DSP_STOP_ACK) != 0;
}

static void link_stop(void);

/* Asked to stop, then shut down by TrustZone, then the always-on processor told that the image is gone. */
static bool
dsp_shutdown(const char *why)
{
	uint64_t answer = ~0ull;
	int32_t result;

	printf("adsp: %u: %s: the audio DSP is asked to stop, then TrustZone to shut it down\n", step, why);
	if (!leaving) {
		link_stop();
	}
	stopped_by_its_word = dsp_ask_to_stop(leaving ? 2000 : 5000);
	result = scm("to shut the audio DSP down", SCM_PAS_SHUTDOWN, SCM_ONE_VALUE, PAS_ADSP, 0, 0, &answer);
	if (result != 0 || answer != 0) {
		printf("adsp: %u: TRUSTZONE DOES NOT SHUT THE AUDIO DSP DOWN: the call returns %d, its answer is %#llx\n", step, result,
		    answer);
		return false;
	}
	printf("adsp: %u: THE AUDIO DSP IS SHUT DOWN\n", step);
	if (popsicle) {
		uint64_t dtb_answer = ~0ull;

		scm("to shut the DSP's device tree down", SCM_PAS_SHUTDOWN, SCM_ONE_VALUE, PAS_ADSP_DTB, 0, 0, &dtb_answer);
	}
	need(&ipcc);
	wr(ipcc.base + IPCC_DISABLE, IPCC_LPASS << 16 | IPCC_SMP2P);
	doorbells();
	dsp_started = false;
	mailbox_send("{class: image, res: load_state, name: adsp, val: off}");
	if (rails_asked) {
		rails(0);
		rails_asked = false;
	}
	return true;
}

/* ---- step 4: TrustZone takes the header ------------------------------------------------------------ */

static bool
step_header(void)
{
	struct smp2p words;
	vm_offset_t page = 0;
	uint64_t answer = ~0ull;
	int32_t result;

	if (image.segments == 0) {
		return false;
	}
	if (dsp_words(&words)) {
		show_words("the DSP has left words in the shared memory", &words);
		announce("ask TrustZone to shut down an audio DSP that a kernel before this one may have left running");
		if (!dsp_shutdown("it may be running")) {
			return false;
		}
		if (!stopped_by_its_word && !option("adsp_again")) {
			printf("adsp: %u: THE AUDIO DSP IS NOT STARTED AGAIN: it was shut down without having acknowledged a stop, and "
			    "with the Wi-Fi's DSP a start after that reset the phone (adsp_again=1 to try all the same)\n", step);
			return false;
		}
	} else {
		printf("adsp: %u: the DSP has left nothing in the shared memory: it has not run since the phone was started\n", step);
	}

	(void)page;
	(void)answer;
	(void)result;
	if (popsicle && !pas_take(&dtb_image)) {
		return false;
	}
	return pas_take(&image);
}

static uint64_t pas_header_low;         /* not 0: the header goes there (below 4 GB) instead of a page of ours */

/* One image's header to TrustZone (its signature checked), in a page of ours, and where the image will be. */
static bool
pas_take(struct mdt_image *im)
{
	vm_offset_t page = 0;
	uint64_t answer = ~0ull;
	int32_t result;
	char what[112];

	snprintf(what, sizeof(what), "hand %s.mdt's header to TrustZone to check its signature (image %#x), in a page of ours",
	    im->stem, im->pas);
	announce(what);
	if (kmem_alloc(kernel_map, &page, PAGE_SIZE, KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		printf("adsp: %u: no memory\n", step);
		return false;
	}
	memcpy((void *)page, im->header, im->header_size);
	for (vm_offset_t line = page; line < page + PAGE_SIZE; line += 64) {
		__asm__ volatile ("dc civac, %0" : : "r" (line));
	}
	settle();
	uint64_t header_phys = kvtophys(page);
	if (pas_header_low != 0) {
		/* (the modem: TrustZone takes no header above 4 GB, 0xffcfffbb; the loader's lowdma, a page per image) */
		volatile uint64_t *low = (volatile uint64_t *)ml_io_map_unmappable(pas_header_low, PAGE_SIZE, VM_WIMG_WCOMB);
		const uint64_t *from = (const uint64_t *)page;

		for (unsigned w = 0; w < PAGE_SIZE / 8; w++) {
			low[w] = from[w];
		}
		__builtin_arm_dsb(0xf);
		ml_io_unmap((vm_offset_t)low, PAGE_SIZE);
		header_phys = pas_header_low;
		printf("adsp: %u: %s's header put below 4 GB, at %#llx\n", step, im->stem, header_phys);
	}
	result = scm("to take the header", SCM_PAS_INIT_IMAGE, SCM_VALUE_AND_BUFFER, im->pas, header_phys, 0, &answer);
	if (result != 0 || answer != 0) {
		printf("adsp: %u: TRUSTZONE DOES NOT TAKE %s'S HEADER: the call returns %d, its answer is %#llx\n", step, im->stem,
		    result, answer);
		return false;
	}
	printf("adsp: %u: TRUSTZONE ACCEPTS %s'S SIGNATURE FROM THIS KERNEL\n", step, im->stem);

	announce("tell TrustZone where the image will be");
	/*
	 * (11-14 20:50) mpss_memfull=1: the modem's whole region (mpss_region 0xeb00000), not only its image's span (0xd800000):
	 * without it the top 19 MB (0x98200000-0x99500000) are never the modem's, and if its IPA driver keeps buffers there, its
	 * first touch of them would meet the memory protection -- the resets came only with the IPA firmware running.
	 */
	if (im->pas == 4 /* MPSS_PAS, defined further down */ && option("mpss_memfull") && im->memory_size > im->size) {
		printf("adsp: %u: the modem gets its whole region: %#x bytes instead of %#x (mpss_memfull)\n", step, im->memory_size, im->size);
		im->size = im->memory_size;
	}
	result = scm("where the image will be", SCM_PAS_MEM_SETUP, SCM_THREE_VALUES, im->pas, im->memory, im->size, &answer);
	if (result != 0 || answer != 0) {
		printf("adsp: %u: TRUSTZONE DOES NOT TAKE THE PLACE: the call returns %d, its answer is %#llx\n", step, result, answer);
		return false;
	}
	printf("adsp: %u: TrustZone takes the place of %s: %#x bytes at %#x\n", step, im->stem, im->size, im->memory);
	return true;
}

/* ---- step 5: the image, in the DSP's memory --------------------------------------------------------- */

static bool image_written;

static uint64_t
segment_word(const struct mdt_image *im, unsigned s, uint32_t at)
{
	uint64_t word = 0;

	for (unsigned b = 0; b < 8 && at + b < im->segment[s].file_size; b++) {
		word |= (uint64_t)im->segment[s].file[at + b] << (8 * b);
	}
	return word;
}

/*
 * One image's segments into its memory, with zeroes where a segment is longer than its file, and read back: eight
 * bytes at a time, and the last few of a segment whose length is no multiple of eight (popsicle's has one of 0x52)
 * byte by byte. How many words differ.
 */
static uint64_t
mdt_write(const struct mdt_image *im, uint64_t *written, uint64_t *cleared)
{
	volatile uint64_t *memory;
	uint64_t wrong = 0;

	memory = (volatile uint64_t *)ml_io_map_unmappable(im->memory, im->memory_size, VM_WIMG_WCOMB);
	snprintf(last_write, sizeof(last_write), "step %u wrote %s at %#x", step, im->stem, im->memory);
	for (unsigned s = 0; s < im->segments; s++) {
		volatile uint64_t *to = memory + im->segment[s].at / 8;
		volatile uint8_t *bytes = (volatile uint8_t *)to;
		uint32_t whole = im->segment[s].memory_size & ~7u;

		if (im->segment[s].at & 7) {
			printf("adsp: %u: a segment of %s that does not begin at a multiple of eight bytes: not written\n", step, im->stem);
			ml_io_unmap((vm_offset_t)memory, im->memory_size);
			return ~0ull;
		}
		for (uint32_t i = 0; i < whole; i += 8) {
			to[i / 8] = segment_word(im, s, i);
		}
		for (uint32_t i = whole; i < im->segment[s].memory_size; i++) {
			bytes[i] = i < im->segment[s].file_size ? im->segment[s].file[i] : 0;
		}
		*written += im->segment[s].file_size;
		*cleared += im->segment[s].memory_size - im->segment[s].file_size;
	}
	settle();
	for (unsigned s = 0; s < im->segments; s++) {
		volatile uint64_t *from = memory + im->segment[s].at / 8;
		volatile uint8_t *bytes = (volatile uint8_t *)from;
		uint32_t whole = im->segment[s].memory_size & ~7u;

		for (uint32_t i = 0; i < whole; i += 8) {
			wrong += from[i / 8] != segment_word(im, s, i);
		}
		for (uint32_t i = whole; i < im->segment[s].memory_size; i++) {
			wrong += bytes[i] != (i < im->segment[s].file_size ? im->segment[s].file[i] : 0);
		}
	}
	settle();
	ml_io_unmap((vm_offset_t)memory, im->memory_size);
	return wrong;
}

static bool
step_image(void)
{
	uint64_t written = 0, cleared = 0, wrong = 0;

	if (image.segments == 0) {
		return false;
	}
	announce("put the image's segments into the audio DSP's memory (memory of nobody's until TrustZone starts the DSP), "
	    "with zeroes where a segment is longer than its file, and read them back");
	if (popsicle) {
		wrong += mdt_write(&dtb_image, &written, &cleared);
	}
	wrong += mdt_write(&image, &written, &cleared);
	printf("adsp: %u: %u segments, %llu bytes written and %llu cleared; read back, %llu words of eight bytes differ\n", step,
	    image.segments + dtb_image.segments, written, cleared, wrong);
	image_written = wrong == 0;
	image_forget();                         /* (it is in the DSP's memory now: what was read of the root, given back) */
	return image_written;
}
/* ---- step 6: our SMP2P item ------------------------------------------------------------------------ */

static struct block smem_lock = { "shared memory's lock", 0x01f43000, 0x1000 };
#define LOCK_OWNER              0x000
#define LOCK_US                 1u

/* Our item made in the partition, as Linux's qcom_smem_alloc_private() makes one (hakios.wifi.c: our_item_make()). */
static bool our_item_make_as(uint32_t partition, uint32_t item);

static bool
our_item_make(uint32_t partition)
{
	return our_item_make_as(partition, ITEM_SMP2P_OURS);
}

/* (2026-11-14) an item of any size: the IPA's filter table item (497, 0x19000) besides our SMP2P items */
static bool our_item_make_size(uint32_t partition, uint32_t item, uint32_t data_size);

static bool
our_item_make_as(uint32_t partition, uint32_t item)
{
	return our_item_make_size(partition, item, (uint32_t)sizeof(struct smp2p));
}

static bool
our_item_make_size(uint32_t partition, uint32_t item, uint32_t data_size)
{
	struct smem_partition header;
	struct smem_entry entry;
	const uint32_t item_size = (data_size + 7) & ~7u, need_bytes = sizeof(entry) + item_size;
	uint32_t owner = ~0u, at;
	bool made = false;

	lck_mtx_lock(&hakios_smem_alloc_lock);         /* (the Wi-Fi's start allocates under the same hardware lock) */
	need(&smem_lock);
	printf("adsp: %u: about to take the lock (%#x), write an entry for item %u with %u bytes behind it at the partition's mark, "
	    "move the mark by %u, and release the lock\n", step, smem_lock.phys + LOCK_OWNER, item, item_size, need_bytes);
	snprintf(last_write, sizeof(last_write), "step %u took the shared memory's lock", step);
	for (uint32_t ms = 0; ms <= 1000; ms++) {
		wr(smem_lock.base + LOCK_OWNER, LOCK_US);
		owner = rd(smem_lock.base + LOCK_OWNER);
		if (owner == LOCK_US) {
			break;
		}
		sleep_ms(1);
	}
	if (owner != LOCK_US) {
		printf("adsp: %u: THE LOCK IS HELD BY PROCESSOR %u AND STAYS SO FOR A SECOND: nothing is written\n", step, owner);
		lck_mtx_unlock(&hakios_smem_alloc_lock);
		return false;
	}
	if (!smem_peek(partition, &header, sizeof(header)) || header.free_uncached > header.free_cached ||
	    header.free_cached > header.size) {
		printf("adsp: %u: the partition's marks make no sense: nothing is written\n", step);
		goto out;
	}
	for (at = sizeof(header); at < header.free_uncached;) {
		if (!smem_peek(partition + at, &entry, sizeof(entry)) || entry.canary != SMEM_CANARY || entry.item == item ||
		    entry.size > header.size) {
			break;
		}
		at += sizeof(entry) + entry.padding_header + entry.size;
	}
	if (at != header.free_uncached) {
		printf("adsp: %u: the partition's entries do not end at its mark (+%#x, the mark is +%#x), or the item has appeared: "
		    "nothing is written\n", step, at, header.free_uncached);
		goto out;
	}
	if (at + need_bytes > header.free_cached) {
		printf("adsp: %u: no room: %u bytes wanted, %u free: nothing is written\n", step, need_bytes, header.free_cached - at);
		goto out;
	}
	smem_poke(partition + at, SMEM_CANARY | item << 16);
	smem_poke(partition + at + 4, item_size);
	smem_poke(partition + at + 8, item_size - data_size);
	smem_poke(partition + at + 12, 0);
	settle();
	smem_poke(partition + __offsetof(struct smem_partition, free_uncached), at + need_bytes);
	settle();
	made = true;
out:
	wr(smem_lock.base + LOCK_OWNER, 0);
	printf("adsp: %u: the lock is released (it reads %u)\n", step, rd(smem_lock.base + LOCK_OWNER));
	lck_mtx_unlock(&hakios_smem_alloc_lock);
	return made;
}

static void glink_reset(void);

static bool
step_our_item(void)
{
	struct smem_partition header;
	struct smp2p ours;
	uint32_t cacheline = 0, size = 0, partition, name[4] = { 0 };

	announce("look for an SMP2P item of ours (429) in our partition with the audio DSP, make it if there is none, and fill it in");
	partition = smem_partition(SMEM_US, SMEM_ADSP, &cacheline, &size);
	if (partition == 0 || !smem_peek(partition, &header, sizeof(header))) {
		printf("adsp: %u: there is no such partition\n", step);
		return false;
	}
	our_item = our_item_find();
	if (our_item != 0) {
		printf("adsp: %u: item %u is there, at %#lx: a kernel before this one made it, and it is used again\n", step,
		    ITEM_SMP2P_OURS, SMEM_PHYS + our_item);
	} else {
		if (!our_item_make(partition)) {
			return false;
		}
		our_item = our_item_find();
		if (our_item == 0) {
			printf("adsp: %u: THE ITEM IS NOT FOUND where it was just made\n", step);
			return false;
		}
		printf("adsp: %u: item %u made, at %#lx\n", step, ITEM_SMP2P_OURS, SMEM_PHYS + our_item);
	}
	/* zeroes; from processor 0 to 2, room for 16 entries, "master-kernel" at zero, feature bit 0; last the version */
	snprintf(last_write, sizeof(last_write), "step %u filled in our SMP2P item", step);
	for (uint32_t at = 0; at < sizeof(ours); at += 4) {
		smem_poke(our_item + at, 0);
	}
	settle();
	smem_poke(our_item, SMP2P_MAGIC);
	smem_poke(our_item + SMP2P_AT_PROCESSORS, SMEM_US | SMEM_ADSP << 16);
	strlcpy((char *)name, OUR_ENTRY_STOP, sizeof(name));
	for (uint32_t word = 0; word < 4; word++) {
		smem_poke(our_item + SMP2P_AT_NAME(0) + 4 * word, name[word]);
	}
	smem_poke(our_item + SMP2P_AT_COUNTS, 16 | 1u << 16);
	smem_poke(our_item + SMP2P_AT_VERSION, SMP2P_RESTART_ACKS << 8);
	settle();
	smem_poke(our_item + SMP2P_AT_VERSION, SMP2P_RESTART_ACKS << 8 | SMP2P_VERSION);
	settle();
	smp2p_agreed = smp2p_restart_acks = smp2p_restart_acked = false;
	need(&ipcc);
	wr(ipcc.base + IPCC_SEND, IPCC_LPASS << 16 | IPCC_SMP2P);
	if (!smem_peek(our_item, &ours, sizeof(ours)) || ours.magic != SMP2P_MAGIC || smp2p_entry(&ours, OUR_ENTRY_STOP) < 0) {
		printf("adsp: %u: OUR ITEM DOES NOT READ BACK AS WRITTEN\n", step);
		return false;
	}
	show_words("our item reads back", &ours);
	glink_reset();
	return true;
}

/* ---- step 7: the DSP, started ---------------------------------------------------------------------- */

/*
 * Android's kernel (this phone, dmesg): the image loaded at 8.92 s, "brought out of reset" at
 * 9.10, "error ready" 40 ms later; the audio services' protection domain up at 9.39.
 * Here (runs 085341 and later): the DSP's SMP2P item appears 17 ms after TrustZone returns, with
 * a ring of its SMP2P and GLINK doorbells; at 41 ms "slave-kernel" says 6, up and asking for its
 * own power, and our request for the rails is given back; at 2.2 s it adds "sleepstate_see".
 * Asked to stop, it acknowledges within 25 ms (0x10e), and it starts again in the same session.
 */

/*
 * The system cache's slice 12 (LLCC_ISLAND1 in mainline's llcc-qcom.c, kaanapali_data): the audio DSP's island
 * memory, whose not being configured is what the DSP has sometimes given up on soon after its start. Read only,
 * on the cache's bank 0 (llcc0_base): the slice's four attributes (LLCC v6: 0x41000 + 64 n, +8, +0x10, +0x14) and
 * its activation status (4 + 4 KiB n). Mainline programs them for every slice at probe (_qcom_llcc_cfg_program_v6:
 * no reserved ways, bonus 0x7fffffff, fixed size, priority 7, 7936 KiB).
 */
#define LLCC_BCAST_PHYS         0x34800000UL    /* llcc_broadcast_base (bank 0's own, 0x31800000, aborts) */
#define LLCC_ISLAND_SLICE       12u

static void
llcc_island(const char *when)
{
	static vm_offset_t base;        /* (mapped once: ml_io_map's mappings are not to be unmapped) */
	uint32_t at = 0x41000 + 64 * LLCC_ISLAND_SLICE;

	if (base == 0 && (base = ml_io_map(LLCC_BCAST_PHYS, 0x65000)) == 0) {
		return;
	}
	tell("adsp: %u: %s: the system cache: version %#x\n", step, when, rd(base + 0x64000));
	tell("adsp: %u: %s: the system cache's slice %u (the DSP's island): attributes %#x %#x %#x %#x, status %#x\n", step,
	    when, LLCC_ISLAND_SLICE, rd(base + at), rd(base + at + 8), rd(base + at + 0x10), rd(base + at + 0x14),
	    rd(base + 4 + 0x1000 * LLCC_ISLAND_SLICE));
}

static bool
step_start(void)
{
	struct smp2p words, last;
	uint64_t answer = ~0ull, started, now, ready_at = 0, limit;
	uint32_t state = 0, rang, changes = 0, wait_seconds = 10;
	int32_t result;
	bool have, spoke = false, handed_over = false;

	if (!image_written) {
		printf("adsp: %u: the image is not in place\n", step);
		return false;
	}
	if (popsicle) {
		llcc_island("before the start");
	}
	PE_parse_boot_argn("adsp_wait", &wait_seconds, sizeof(wait_seconds));
	bzero(&last, sizeof(last));
	have = dsp_words(&last);
	announce("listen for the audio DSP's doorbells, ask RPMh for its rails, tell the always-on processor that its image is "
	    "loaded, and ask TrustZone to authenticate the image and let the DSP out of reset");
	need(&ipcc);
	for (unsigned i = 0; i < 8 && (rang = rd(ipcc.base + IPCC_RECEIVED)) != IPCC_NOBODY && rang >> 16 == IPCC_LPASS; i++) {
		put(&ipcc, "heard", IPCC_CLEAR, rang);
	}
	put(&ipcc, "listened for", IPCC_ENABLE, IPCC_LPASS << 16 | IPCC_SMP2P);
	put(&ipcc, "listened for", IPCC_ENABLE, IPCC_LPASS << 16 | IPCC_GLINK);
	bzero(&doorbell, sizeof(doorbell));
	lck_mtx_lock(&dsp_lock);
	if (!rails(384)) {
		lck_mtx_unlock(&dsp_lock);
		return false;
	}
	rails_asked = true;
	if (!mailbox_send("{class: image, res: load_state, name: adsp, val: on}")) {
		rails(0);
		rails_asked = false;
		lck_mtx_unlock(&dsp_lock);
		return false;
	}
	/*
	 * Bring-up switches (2026-10-31: a step 7 reset the phone, steps 1 to 6 were fine): adsp_noauth=1 stops here,
	 * before TrustZone is asked to start anything; adsp_dtb_only=1 has it start the DSP's device tree alone
	 */
	if (option("adsp_noauth")) {
		printf("adsp: %u: stopped before TrustZone starts anything (adsp_noauth): rails, mailbox and doorbells were fine\n",
		    step);
		mailbox_send("{class: image, res: load_state, name: adsp, val: off}");
		rails(0);
		rails_asked = false;
		lck_mtx_unlock(&dsp_lock);
		return false;
	}
	/* popsicle: the ways to memory the authentication and the DSP need, voted first (bcms(); adsp_nobcm=1: not) */
	if (popsicle && !option("adsp_nobcm")) {
		bcms(true);
	}
	/* popsicle: the DSP's device tree first (Linux's adsp_start: dtb_pas_id before pas_id) */
	result = 0;
	answer = 0;
	if (popsicle) {
		result = scm("to authenticate the DSP's device tree (adsp_dtb)", SCM_PAS_AUTH_AND_RESET, SCM_ONE_VALUE, PAS_ADSP_DTB, 0, 0,
		    &answer);
		printf("adsp: %u: the DSP's device tree: %s (%d, %#llx)\n", step, result == 0 && answer == 0 ? "TAKEN" : "NOT TAKEN", result,
		    answer);
		if (option("adsp_dtb_only")) {
			printf("adsp: %u: the DSP itself not started (adsp_dtb_only)\n", step);
			mailbox_send("{class: image, res: load_state, name: adsp, val: off}");
			rails(0);
			rails_asked = false;
			lck_mtx_unlock(&dsp_lock);
			return false;
		}
	}
	if (result == 0 && answer == 0) {
		result = scm("to authenticate the audio DSP's image and start it", SCM_PAS_AUTH_AND_RESET, SCM_ONE_VALUE, PAS_ADSP, 0, 0,
		    &answer);
	}
	doorbell.since = started = now_us();
	image_written = false;
	if (result != 0 || answer != 0) {
		printf("adsp: %u: TRUSTZONE DOES NOT START THE AUDIO DSP: the call returns %d, its answer is %#llx\n", step, result,
		    answer);
		mailbox_send("{class: image, res: load_state, name: adsp, val: off}");
		rails(0);
		rails_asked = false;
		lck_mtx_unlock(&dsp_lock);
		return false;
	}
	dsp_started = true;
	lck_mtx_unlock(&dsp_lock);
	printf("adsp: %u: TRUSTZONE HAS AUTHENTICATED THE IMAGE AND LET THE AUDIO DSP OUT OF RESET; watching for %u s\n", step,
	    wait_seconds);
	limit = started + wait_seconds * 1000000ull;
	for (;;) {
		now = now_us();
		if (now >= limit || !dsp_started) {
			break;
		}
		doorbells();
		spoke = spoke || doorbell.glink + doorbell.smp2p != 0;
		if (dsp_words(&words) && (!have || memcmp(&words, &last, sizeof(words)) != 0)) {
			char when[64];

			snprintf(when, sizeof(when), "+%llu.%03llu ms: the DSP's item %s", (now - started) / 1000, (now - started) % 1000,
			    have ? "changes" : "APPEARS");
			if (changes++ < 40) {
				show_words(when, &words);
			}
			last = words;
			have = spoke = true;
			dsp_listen(&words);
			state = dsp_state(&words);
			if ((state & DSP_READY) && ready_at == 0) {
				ready_at = now;
				limit = now + 3000000ull;
				printf("adsp: %u: THE AUDIO DSP SAYS IT IS UP: \"slave-kernel\" says %#x, %llu.%03llu ms after TrustZone started "
				    "it\n", step, state, (now - started) / 1000, (now - started) % 1000);
			}
			if ((state & DSP_HANDOVER) && !handed_over) {
				handed_over = true;
				printf("adsp: %u: the DSP says it has asked for its own power (bit 2), %llu.%03llu ms after the start: ours is "
				    "given back\n", step, (now - started) / 1000, (now - started) % 1000);
				lck_mtx_lock(&dsp_lock);
				if (rails_asked) {
					rails(0);
					rails_asked = false;
				}
				lck_mtx_unlock(&dsp_lock);
			}
			if (state & DSP_FATAL) {
				printf("adsp: %u: THE AUDIO DSP SAYS IT HAS GIVEN UP\n", step);
				if (popsicle) {
					llcc_island("given up");
				}
				show_crash_reason();
				break;
			}
		}
		sleep_us(200);
	}
	printf("adsp: %u: the watch is over after %llu ms; its doorbells heard: GLINK %u, SMP2P %u\n", step,
	    (now_us() - started) / 1000, doorbell.glink, doorbell.smp2p);
	show_partition();
	if (our_item != 0 && smem_peek(our_item, &words, sizeof(words))) {
		show_words("our item (429) now", &words);
	}
	{
		/* (what is at the bottom of our partition, entry by entry, as it is now) */
		uint32_t cacheline = 0, size = 0, partition = smem_partition(SMEM_US, SMEM_ADSP, &cacheline, &size);
		struct smem_partition header;
		struct smem_entry entry;

		if (partition != 0 && smem_peek(partition, &header, sizeof(header))) {
			printf("adsp: %u: the partition's header: hosts %u and %u, size %#x, free from the bottom at +%#x, from the top at "
			    "+%#x; the table's line size %u\n", step, header.host0, header.host1, header.size, header.free_uncached,
			    header.free_cached, cacheline);
			for (uint32_t at = sizeof(header), n = 0; at + sizeof(entry) <= header.size && n < 8; n++) {
				smem_peek(partition + at, &entry, sizeof(entry));
				printf("adsp: %u:   +%#x: canary %#x item %u size %u padding %u/%u\n", step, at, entry.canary, entry.item,
				    entry.size, entry.padding_data, entry.padding_header);
				if (entry.canary != SMEM_CANARY) {
					break;
				}
				at += sizeof(entry) + entry.padding_header + entry.size;
			}
		}
	}
	if (state & DSP_FATAL) {
		return false;
	}
	if (ready_at == 0) {
		printf("adsp: %u: %s\n", step, spoke ? "THE AUDIO DSP RUNS BUT HAS NOT SAID \"UP\"" : "NOT A WORD FROM THE AUDIO DSP");
		show_crash_reason();
	}
	return ready_at != 0;
}

/* ---- GLINK (hakios.wifi.c; items 478 to 480 of our partition with the audio DSP) ------------------- */

#define ITEM_GLINK_DESCRIPTOR   478
#define ITEM_GLINK_OUR_QUEUE    479
#define ITEM_GLINK_THEIR_QUEUE  480
#define GLINK_OUR_TAIL          0
#define GLINK_OUR_HEAD          4
#define GLINK_THEIR_TAIL        8
#define GLINK_THEIR_HEAD        12
#define GLINK_RESERVE           16

enum {
	GLINK_VERSION = 0, GLINK_VERSION_ACK = 1, GLINK_OPEN = 2, GLINK_CLOSE = 3, GLINK_OPEN_ACK = 4, GLINK_INTENT = 5,
	GLINK_DONE = 6, GLINK_INTENT_REQUEST = 7, GLINK_INTENT_REQUEST_ACK = 8, GLINK_DATA = 9, GLINK_CLOSE_ACK = 11,
	GLINK_DATA_MORE = 12, GLINK_READ_NOTIFY = 13, GLINK_DONE_REUSE = 14, GLINK_SIGNALS = 15,
};
#define GLINK_VERSION_1         1
#define GLINK_INTENT_REUSE      1u

struct glink_message {
	uint16_t command, param1;
	uint32_t param2;
};
struct glink_packet {
	struct glink_packet *next;
	uint32_t length;
	uint8_t data[];
};

/*
 * The channels we answer when the DSP opens them, each with our number for it and the intents
 * we give it when it is open both ways (how many buffers of which size the DSP may send into):
 * IPCRTR, which carries QRTR (dt: qcom,intents of qcom,adsp_qrtr), and apr_audio_svc, which
 * carries APR, the audio services' own protocol (below; Android's apr_tal_rpmsg.c asks for no
 * particular intents: what the DSP sends there is a few hundred bytes, up to a few kilobytes).
 */
/*
 * ... and on popsicle "adsp_apps", which carries GPR, AudioReach's protocol (APR's successor): declared under our
 * side of the link in the tree (glink-edge/qcom,gpr, qcom,intents = 0x200 x 20), so ours to open, as Linux's GLINK
 * opens the channels its own tree names; the DSP answers it.
 */
enum { CHANNEL_QRTR, CHANNEL_APR, CHANNEL_PMIC, CHANNEL_GPR, CHANNEL_FASTRPC, CHANNELS };
static void gpr_input(const uint8_t *data, uint32_t length);
static void frpc_input(const uint8_t *data, uint32_t length);  /* (board/fastrpc_sm8850.h, frpc=1) */

struct glink_channel {
	const char *name;
	uint32_t ours;                          /* our number for it */
	struct {
		uint32_t size, count;
	} intents[3];
	uint32_t theirs;                        /* the DSP's number for it; 0: it has not opened it */
	bool asked, acknowledged, open;         /* our open sent; acknowledged; both ways done and our intents told */
	bool request_answered, request_granted; /* our last request for an intent */
	struct {
		uint32_t id, size;
		bool there, in_use;
	} their_intents[128];                   /* what we may send into */
	struct {
		uint32_t size, fill;
		uint8_t *data;
	} our_intents[24];                      /* what the DSP may send into; an intent's number is its place here + 1 */
	uint32_t our_intent_count;
	struct glink_packet *first, *last;      /* received, in order */
};

static LCK_MTX_DECLARE(glink_lock, &adsp_lock_group);
static struct {
	uint32_t descriptor, ours, ours_size, theirs, theirs_size;
	bool up, broken;
	uint32_t features;
	bool agreed;
	struct glink_channel channel[CHANNELS];
	uint32_t said, heard, trace;
	char others[4][33];                     /* the channels the DSP opens that nobody here speaks (for the log) */
} glink = {
	.channel = {
		[CHANNEL_QRTR] = { .name = "IPCRTR", .ours = 1, .intents = { { 0x800, 5 }, { 0x2000, 3 }, { 0x4400, 2 } } },
		[CHANNEL_APR] = { .name = "apr_audio_svc", .ours = 2, .intents = { { 0x200, 8 }, { 0x1000, 4 }, { 0x2000, 2 } } },
		/* the battery manager's (battmgr below): answers of a few dozen bytes, a name of 128 */
		[CHANNEL_PMIC] = { .name = "PMIC_RTR_ADSP_APPS", .ours = 3, .intents = { { 0x200, 6 }, { 0x1000, 2 }, { 0, 0 } } },
		[CHANNEL_GPR] = { .name = "adsp_apps", .ours = 4, .intents = { { 0x200, 20 }, { 0x1000, 2 }, { 0, 0 } } },
		/*
		 * (2026-12-02) FastRPC, the sensors PD's file service (board/fastrpc_sm8850.h; dt: lpass qcom,fastrpc, intents
		 * 0x181 x 64): the DSP's answers are 16 to 32 bytes, one call at a time here. Answered only with frpc=1 (the
		 * name is put out of reach otherwise, hakios_sm8850_adsp_init()).
		 */
		[CHANNEL_FASTRPC] = { .name = "fastrpcglink-apps-dsp", .ours = 5, .intents = { { 0x200, 16 }, { 0x1000, 2 }, { 0, 0 } } },
	},
};

static struct glink_channel *
glink_theirs(uint32_t theirs)
{
	for (unsigned c = 0; c < CHANNELS; c++) {
		if (glink.channel[c].theirs != 0 && glink.channel[c].theirs == theirs) {
			return &glink.channel[c];
		}
	}
	return NULL;
}

static bool
glink_find(void)
{
	uint32_t size = 0;

	glink.descriptor = smem_item(ITEM_GLINK_DESCRIPTOR, &size);
	if (glink.descriptor == 0 || size != 32) {
		return false;
	}
	glink.ours = smem_item(ITEM_GLINK_OUR_QUEUE, &glink.ours_size);
	glink.theirs = smem_item(ITEM_GLINK_THEIR_QUEUE, &glink.theirs_size);
	return glink.ours != 0 && glink.theirs != 0 && glink.ours_size >= 1024 && glink.theirs_size >= 1024 &&
	       !(glink.ours_size & 7) && !(glink.theirs_size & 7);
}

static void
glink_reset(void)
{
	uint32_t size = 0, descriptor = smem_item(ITEM_GLINK_DESCRIPTOR, &size);

	if (descriptor == 0 || size != 32) {
		printf("adsp: %u: GLINK's descriptor (item %u) is not there: nothing to reset\n", step, ITEM_GLINK_DESCRIPTOR);
		return;
	}
	printf("adsp: %u: GLINK's descriptor at %#lx: our queue read to %#x and written to %#x, the DSP's read to %#x and written "
	    "to %#x\n", step, SMEM_PHYS + descriptor, smem_word(descriptor + GLINK_OUR_TAIL), smem_word(descriptor + GLINK_OUR_HEAD),
	    smem_word(descriptor + GLINK_THEIR_TAIL), smem_word(descriptor + GLINK_THEIR_HEAD));
	if (smem_word(descriptor + GLINK_OUR_HEAD) != 0 || smem_word(descriptor + GLINK_THEIR_TAIL) != 0) {
		printf("adsp: %u: about to write our two marks there (+4, +8): 0\n", step);
		smem_poke(descriptor + GLINK_OUR_HEAD, 0);
		smem_poke(descriptor + GLINK_THEIR_TAIL, 0);
		settle();
	}
}

static uint32_t
glink_waiting(void)
{
	uint32_t head = smem_word(glink.descriptor + GLINK_THEIR_HEAD), tail = smem_word(glink.descriptor + GLINK_THEIR_TAIL);

	if (head >= glink.theirs_size || tail >= glink.theirs_size) {
		return 0;
	}
	return head >= tail ? head - tail : glink.theirs_size - tail + head;
}

static void
glink_peek(void *to, uint32_t offset, uint32_t count)
{
	uint32_t at = (smem_word(glink.descriptor + GLINK_THEIR_TAIL) + offset) % glink.theirs_size;

	/* (2026-12-14, heat) four bytes a load where aligned and not across the ring's end (see smem_peek()) */
	for (uint32_t i = 0; i < count;) {
		uint32_t pos = (at + i) % glink.theirs_size;

		if (((glink.theirs + pos) & 3) == 0 && count - i >= 4 && pos + 4 <= glink.theirs_size) {
			uint32_t word = *(const volatile uint32_t *)(const volatile void *)(smem + glink.theirs + pos);

			memcpy((uint8_t *)to + i, &word, sizeof(word));
			i += 4;
		} else {
			((uint8_t *)to)[i] = smem[glink.theirs + pos];
			i++;
		}
	}
}

static void
glink_advance(uint32_t count)
{
	smem_poke(glink.descriptor + GLINK_THEIR_TAIL, (smem_word(glink.descriptor + GLINK_THEIR_TAIL) + count) % glink.theirs_size);
}

static uint32_t
glink_room(void)
{
	uint32_t head = smem_word(glink.descriptor + GLINK_OUR_HEAD), tail = smem_word(glink.descriptor + GLINK_OUR_TAIL), room;

	if (head >= glink.ours_size || tail >= glink.ours_size) {
		return 0;
	}
	room = tail <= head ? glink.ours_size - head + tail : tail - head;
	return room < GLINK_RESERVE ? 0 : room - GLINK_RESERVE;
}

/*
 * (2026-12-07) The link's thread looks every millisecond while anything comes or goes, and every LINK_IDLE_US once nothing has
 * for LINK_IDLE_ROUNDS looks: a thousand wake-ups a second on a still phone were 1.7 s of CPU in 30 (with the modem's link,
 * the top of kernel_task) and kept the cores from resting. Whatever is sent wakes it at once (link_kick), so an answer to it is
 * looked for within the millisecond as before; only the first word of the DSP's own after a quiet spell waits up to 5 ms.
 * Boot-arg link_idle_us=1000: every millisecond always, as before.
 */
#define LINK_IDLE_ROUNDS        5       /* (heat3 had 100: the sensor hub's readings, many a second, kept it at 1 ms all along) */
static uint32_t link_idle_us = 5000;
static volatile uint32_t link_kick;

static bool
glink_put(const void *first, uint32_t first_length, const void *second, uint32_t second_length)
{
	volatile uint8_t *queue = (volatile uint8_t *)(uintptr_t)smem + glink.ours;
	uint32_t head = smem_word(glink.descriptor + GLINK_OUR_HEAD), length = first_length + second_length;
	uint32_t padded = (length + 7) & ~7u;

	if (!glink.up || glink_room() < padded) {
		return false;
	}
	for (uint32_t i = 0; i < padded; i++) {
		queue[(head + i) % glink.ours_size] = i < first_length ? ((const uint8_t *)first)[i] :
		    i < length ? ((const uint8_t *)second)[i - first_length] : 0;
	}
	settle();
	smem_poke(glink.descriptor + GLINK_OUR_HEAD, (head + padded) % glink.ours_size);
	settle();
	wr(ipcc.base + IPCC_SEND, IPCC_LPASS << 16 | IPCC_GLINK);
	glink.said++;
	link_kick++;
	thread_wakeup((event_t)&link_kick);
	return true;
}

static const char *
glink_name(unsigned command)
{
	static const char *const names[] = {
		"version", "version-ack", "open", "close", "open-ack", "intent", "done", "intent-request", "intent-request-ack",
		"data", "10", "close-ack", "data-more", "read-notify", "done-reuse", "signals"
	};

	return command < sizeof(names) / sizeof(names[0]) ? names[command] : "?";
}

static void
glink_say(unsigned command, uint32_t param1, uint32_t param2, const void *more, uint32_t more_length)
{
	struct glink_message message = { .command = (uint16_t)command, .param1 = (uint16_t)param1, .param2 = param2 };
	bool sent = glink_put(&message, sizeof(message), more, more_length);

	if (glink.trace > 0 || !sent) {
		glink.trace -= glink.trace > 0;
		printf("adsp: glink: > %s %u %#x%s\n", glink_name(command), param1, param2, sent ? "" : ": NO ROOM IN OUR QUEUE, not sent");
	}
}

static bool
glink_offer(struct glink_channel *channel, uint32_t size)
{
	uint32_t words[2] = { size, channel->our_intent_count + 1 }, i = channel->our_intent_count;

	if (i >= sizeof(channel->our_intents) / sizeof(channel->our_intents[0]) || size == 0 || size > 0x10000) {
		return false;
	}
	if (channel->our_intents[i].data == NULL || channel->our_intents[i].size != size) {
		channel->our_intents[i].data = kalloc_data(size, Z_WAITOK | Z_ZERO);
	}
	if (channel->our_intents[i].data == NULL) {
		return false;
	}
	channel->our_intents[i].size = size;
	channel->our_intents[i].fill = 0;
	channel->our_intent_count++;
	glink_say(GLINK_INTENT, channel->ours, 1, words, sizeof(words));
	return true;
}

/* Everything the DSP has put into its queue, taken out and acted on (Linux's qcom_glink_native_rx()). With glink_lock held. */
static void
glink_pump(void)
{
	struct glink_message message;
	struct glink_channel *channel;
	uint32_t words[4];
	char name[33];

	while (glink.up && !glink.broken) {
		uint32_t waiting = glink_waiting(), length = sizeof(message);

		if (waiting < sizeof(message)) {
			return;
		}
		glink_peek(&message, 0, sizeof(message));
		if (message.command == GLINK_OPEN) {
			length += message.param2;
		} else if (message.command == GLINK_INTENT) {
			length += 8 * message.param2;
		} else if (message.command == GLINK_DATA || message.command == GLINK_DATA_MORE) {
			if (waiting < 16) {
				return;
			}
			glink_peek(words, 8, 8);
			length = 16 + words[0];
		}
		length = (length + 7) & ~7u;
		if (length > glink.theirs_size - 8) {
			printf("adsp: glink: A MESSAGE OF %u BYTES (%s %u %#x): not believed, and nothing more is read\n", length,
			    glink_name(message.command), message.param1, message.param2);
			glink.broken = true;
			return;
		}
		if (waiting < length) {
			return;
		}
		glink.heard++;
		if (glink.trace > 0 && message.command != GLINK_DATA && message.command != GLINK_DATA_MORE &&
		    message.command != GLINK_INTENT && message.command != GLINK_DONE_REUSE) {
			glink.trace--;
			printf("adsp: glink: < %s %u %#x\n", glink_name(message.command), message.param1, message.param2);
		}
		switch (message.command) {
		case GLINK_VERSION:
			if (message.param1 == GLINK_VERSION_1) {
				glink.features &= message.param2;
			}
			glink_advance(length);
			glink_say(GLINK_VERSION_ACK, GLINK_VERSION_1, glink.features, NULL, 0);
			break;
		case GLINK_VERSION_ACK:
			glink_advance(length);
			if (message.param1 == GLINK_VERSION_1 && message.param2 == glink.features) {
				glink.agreed = true;
			} else if (message.param1 != 0) {
				glink.features &= message.param2;
				glink_say(GLINK_VERSION, GLINK_VERSION_1, glink.features, NULL, 0);
			}
			break;
		case GLINK_OPEN:
			bzero(name, sizeof(name));
			glink_peek(name, sizeof(message), message.param2 < sizeof(name) - 1 ? message.param2 : sizeof(name) - 1);
			glink_advance(length);
			channel = NULL;
			for (unsigned c = 0; c < CHANNELS; c++) {
				if (strcmp(name, glink.channel[c].name) == 0) {
					channel = &glink.channel[c];
				}
			}
			if (channel == NULL) {
				printf("adsp: glink: the DSP opens \"%s\" as its channel %u: left unanswered, nobody here speaks it\n", name,
				    message.param1);
				for (unsigned i = 0; i < 4; i++) {
					if (glink.others[i][0] == 0) {
						strlcpy(glink.others[i], name, sizeof(glink.others[i]));
						break;
					}
				}
				break;
			}
			printf("adsp: glink: the DSP opens \"%s\" as its channel %u: acknowledged, and opened from our side as channel %u\n",
			    name, message.param1, channel->ours);
			channel->theirs = message.param1;
			glink_say(GLINK_OPEN_ACK, channel->theirs, 0, NULL, 0);
			if (!channel->asked) {
				uint32_t size = (uint32_t)strlen(channel->name) + 1;

				bzero(name, sizeof(name));
				strlcpy(name, channel->name, sizeof(name));
				glink_say(GLINK_OPEN, channel->ours, size, name, (size + 7) & ~7u);
				channel->asked = true;
			}
			break;
		case GLINK_OPEN_ACK:
			glink_advance(length);
			for (unsigned c = 0; c < CHANNELS; c++) {
				if (message.param1 == glink.channel[c].ours) {
					glink.channel[c].acknowledged = true;
				}
			}
			break;
		case GLINK_INTENT:
			channel = glink_theirs(message.param1);
			for (uint32_t i = 0; channel != NULL && i < message.param2; i++) {
				int slot = -1;

				glink_peek(words, 8 + 8 * i, 8);
				/*
				 * a place of its own, or (all taken: on adsp_apps the DSP offers well over a hundred intents
				 * of 128 bytes) the smallest free one's, when smaller: an intent granted on request is not lost
				 */
				for (unsigned n = 0; n < sizeof(channel->their_intents) / sizeof(channel->their_intents[0]); n++) {
					if (!channel->their_intents[n].there || channel->their_intents[n].id == words[1]) {
						slot = (int)n;
						break;
					}
					if (!channel->their_intents[n].in_use && channel->their_intents[n].size < words[0] &&
					    (slot < 0 || channel->their_intents[n].size < channel->their_intents[slot].size)) {
						slot = (int)n;
					}
				}
				if (slot >= 0) {
					channel->their_intents[slot].there = true;
					channel->their_intents[slot].in_use = false;
					channel->their_intents[slot].size = words[0];
					channel->their_intents[slot].id = words[1];
				}
			}
			glink_advance(length);
			break;
		case GLINK_DONE:
		case GLINK_DONE_REUSE:
			channel = glink_theirs(message.param1);
			for (unsigned n = 0; channel != NULL && n < sizeof(channel->their_intents) / sizeof(channel->their_intents[0]); n++) {
				if (channel->their_intents[n].there && channel->their_intents[n].id == message.param2) {
					channel->their_intents[n].in_use = false;
					channel->their_intents[n].there = message.command == GLINK_DONE_REUSE;
				}
			}
			glink_advance(length);
			break;
		case GLINK_INTENT_REQUEST:
			glink_advance(length);
			if ((channel = glink_theirs(message.param1)) != NULL) {
				bool granted = glink_offer(channel, message.param2);

				glink_say(GLINK_INTENT_REQUEST_ACK, channel->ours, granted, NULL, 0);
			}
			break;
		case GLINK_INTENT_REQUEST_ACK:
			glink_advance(length);
			for (unsigned c = 0; c < CHANNELS; c++) {
				if (message.param1 == glink.channel[c].theirs || message.param1 == glink.channel[c].ours) {
					glink.channel[c].request_answered = true;
					glink.channel[c].request_granted = message.param2 != 0;
				}
			}
			break;
		case GLINK_DATA:
		case GLINK_DATA_MORE: {
			uint32_t intent = message.param2 - 1;

			channel = glink_theirs(message.param1);
			if (channel == NULL || intent >= channel->our_intent_count ||
			    words[0] > channel->our_intents[intent].size - channel->our_intents[intent].fill) {
				printf("adsp: glink: < data of %u bytes on channel %u for intent %u: NOT OURS OR TOO MUCH, dropped\n", words[0],
				    message.param1, message.param2);
				glink_advance(length);
				break;
			}
			glink_peek(channel->our_intents[intent].data + channel->our_intents[intent].fill, 16, words[0]);
			channel->our_intents[intent].fill += words[0];
			glink_advance(length);
			if (words[1] == 0) {
				struct glink_packet *packet = kalloc_data(sizeof(*packet) + channel->our_intents[intent].fill, Z_WAITOK);

				if (packet != NULL) {
					packet->next = NULL;
					packet->length = channel->our_intents[intent].fill;
					memcpy(packet->data, channel->our_intents[intent].data, packet->length);
					if (channel->last != NULL) {
						channel->last->next = packet;
					} else {
						channel->first = packet;
					}
					channel->last = packet;
				}
				channel->our_intents[intent].fill = 0;
				glink_say(GLINK_DONE_REUSE, channel->ours, message.param2, NULL, 0);
			}
			break;
		}
		case GLINK_READ_NOTIFY:
			glink_advance(length);
			wr(ipcc.base + IPCC_SEND, IPCC_LPASS << 16 | IPCC_GLINK);
			break;
		case GLINK_CLOSE:
			glink_advance(length);
			glink_say(GLINK_CLOSE_ACK, message.param1, 0, NULL, 0);
			if ((channel = glink_theirs(message.param1)) != NULL) {
				printf("adsp: glink: THE DSP CLOSES \"%s\"\n", channel->name);
				channel->open = false;
				channel->theirs = 0;
			}
			break;
		case GLINK_CLOSE_ACK:
		case GLINK_SIGNALS:
			glink_advance(length);
			break;
		default:
			printf("adsp: glink: A MESSAGE THIS DOES NOT KNOW (%u, %u, %#x): nothing more is read\n", message.command,
			    message.param1, message.param2);
			glink.broken = true;
			return;
		}
		for (unsigned c = 0; c < CHANNELS; c++) {
			channel = &glink.channel[c];
			if (channel->theirs != 0 && channel->acknowledged && !channel->open) {
				channel->open = true;
				printf("adsp: glink: THE CHANNEL \"%s\" IS OPEN both ways (ours %u, the DSP's %u); telling the DSP our intents\n",
				    channel->name, channel->ours, channel->theirs);
				for (unsigned i = 0; i < 3; i++) {
					for (unsigned n = 0; n < channel->intents[i].count; n++) {
						glink_offer(channel, channel->intents[i].size);
					}
				}
			}
		}
	}
}

/* One whole message to the DSP on a channel; waits up to five seconds for an intent of the DSP's that it fits. */
static int
glink_send(struct glink_channel *channel, const void *data, uint32_t length)
{
	struct {
		struct glink_message message;
		uint32_t size, left;
	} header = { { GLINK_DATA, (uint16_t)channel->ours, 0 }, length, 0 };
	bool asked = false, fits;
	int found = -1;

	lck_mtx_lock(&glink_lock);
	if (glink.up && length + sizeof(header) + 8 > glink.ours_size - GLINK_RESERVE) {
		lck_mtx_unlock(&glink_lock);
		return EMSGSIZE;
	}
	for (unsigned waited = 0;; waited++) {
		glink_pump();
		if (!glink.up || !channel->open || glink.broken) {
			lck_mtx_unlock(&glink_lock);
			return ENOTCONN;
		}
		found = -1;
		fits = false;
		for (unsigned n = 0; n < sizeof(channel->their_intents) / sizeof(channel->their_intents[0]); n++) {
			if (!channel->their_intents[n].there || channel->their_intents[n].size < length) {
				continue;
			}
			fits = true;
			if (!channel->their_intents[n].in_use &&
			    (found < 0 || channel->their_intents[n].size < channel->their_intents[found].size)) {
				found = (int)n;
			}
		}
		if (found >= 0 && glink_room() >= ((length + sizeof(header) + 7) & ~7u)) {
			break;
		}
		if (!fits && !asked) {
			channel->request_answered = false;
			glink_say(GLINK_INTENT_REQUEST, channel->ours, length, NULL, 0);
			asked = true;
		}
		if (waited >= 5000 || (!fits && asked && channel->request_answered && !channel->request_granted)) {
			printf("adsp: glink: %u bytes on \"%s\" not sent after %u ms: an intent %s, %s (asked %d, answered %d, granted %d); "
			    "room in our queue %u\n", length, channel->name, waited, fits ? "fits" : "DOES NOT FIT", found >= 0 ? "free" :
			    "NONE FREE", asked, channel->request_answered, channel->request_granted, glink_room());
			unsigned count = 0, in_use = 0, largest = 0;

			for (unsigned n = 0; n < sizeof(channel->their_intents) / sizeof(channel->their_intents[0]); n++) {
				if (channel->their_intents[n].there) {
					count++;
					in_use += channel->their_intents[n].in_use;
					largest = MAX(largest, channel->their_intents[n].size);
				}
			}
			printf("adsp: glink:   the DSP's intents there: %u (%u in use), the largest %u bytes\n", count, in_use, largest);
			lck_mtx_unlock(&glink_lock);
			return found < 0 ? ENOBUFS : EAGAIN;
		}
		lck_mtx_unlock(&glink_lock);
		sleep_ms(1);
		lck_mtx_lock(&glink_lock);
	}
	channel->their_intents[found].in_use = true;
	header.message.param2 = channel->their_intents[found].id;
	glink_put(&header, sizeof(header), data, length);
	lck_mtx_unlock(&glink_lock);
	return 0;
}

/* ---- QRTR: hello, and the services the DSP tells of (hakios.wifi.c, without ports of our own yet) ---- */

#define QRTR_US                 1u
#define QRTR_CONTROL            0xfffffffeu
enum { QRTR_DATA = 1, QRTR_HELLO = 2, QRTR_BYE = 3, QRTR_NEW_SERVER = 4, QRTR_DEL_SERVER = 5, QRTR_DEL_CLIENT = 6, QRTR_RESUME_TX = 7,
       QRTR_NEW_LOOKUP = 10, QRTR_DEL_LOOKUP = 11 };

struct qrtr_header {
	uint32_t version, type, from_node, from_port, confirm, size, to_node, to_port;
};

#define QMI_OUR_PORT            0x4001          /* our QMI client's QRTR port (below: qmi_input) */
static void qmi_input(const uint8_t *data, uint32_t length);
struct qrtr_control {
	uint32_t command;
	uint32_t words[4];
};

static struct {
	uint32_t service, instance, node, port;
	bool there;
} qrtr_servers[64];
static uint32_t qrtr_peer, qrtr_in, qrtr_out, qrtr_hellos, qrtr_lookups;

static int
qrtr_out_packet(uint32_t type, uint32_t from_port, uint32_t to_node, uint32_t to_port, const void *data, uint32_t length)
{
	uint32_t padded = (length + 3) & ~3u;
	struct qrtr_header *packet;
	int error;

	packet = kalloc_data(sizeof(*packet) + padded, Z_WAITOK | Z_ZERO);
	if (packet == NULL) {
		return ENOMEM;
	}
	packet->version = 1;
	packet->type = type;
	packet->from_node = QRTR_US;
	packet->from_port = from_port;
	packet->size = length;
	packet->to_node = to_node;
	packet->to_port = to_port;
	memcpy(packet + 1, data, length);
	error = glink_send(&glink.channel[CHANNEL_QRTR], packet, (uint32_t)sizeof(*packet) + padded);
	kfree_data(packet, sizeof(*packet) + padded);
	qrtr_out += error == 0;
	return error;
}

/* (2026-12-02) ssc=N: the sensors, from the DSP's sensor hub (QMI service 400) -- board/ssc_sm8850.h */
#include "ssc_sm8850.h"

static void
qrtr_control(const struct qrtr_header *header, const struct qrtr_control *control)
{
	struct qrtr_control hello = { .command = QRTR_HELLO };
	int found = -1, error;

	switch (control->command) {
	case QRTR_HELLO:
		if (qrtr_hellos++ != 0) {
			break;
		}
		error = qrtr_out_packet(QRTR_HELLO, QRTR_CONTROL, header->from_node, QRTR_CONTROL, &hello, sizeof(hello));
		printf("adsp: qrtr: HELLO FROM NODE %u; ours to it: %s\n", header->from_node, error == 0 ? "SENT" : "NOT SENT");
		break;
	case QRTR_NEW_SERVER:
		for (unsigned i = 0; i < sizeof(qrtr_servers) / sizeof(qrtr_servers[0]); i++) {
			if (qrtr_servers[i].there && qrtr_servers[i].node == control->words[2] && qrtr_servers[i].port == control->words[3]) {
				found = (int)i;
				break;
			}
			if (!qrtr_servers[i].there && found < 0) {
				found = (int)i;
			}
		}
		if (found >= 0) {
			qrtr_servers[found].there = true;
			qrtr_servers[found].service = control->words[0];
			qrtr_servers[found].instance = control->words[1];
			qrtr_servers[found].node = control->words[2];
			qrtr_servers[found].port = control->words[3];
		}
		printf("adsp: qrtr: a service: %u (%#x), version %u, instance %u, at node %u port %u\n", control->words[0],
		    control->words[0], control->words[1] & 0xff, control->words[1] >> 8, control->words[2], control->words[3]);
		break;
	case QRTR_DEL_SERVER:
		printf("adsp: qrtr: service %u at node %u port %u has gone\n", control->words[0], control->words[2], control->words[3]);
		for (unsigned i = 0; i < sizeof(qrtr_servers) / sizeof(qrtr_servers[0]); i++) {
			if (qrtr_servers[i].there && qrtr_servers[i].node == control->words[2] && qrtr_servers[i].port == control->words[3]) {
				qrtr_servers[i].there = false;
			}
		}
		break;
	case QRTR_NEW_LOOKUP:
		/* the DSP looks for a service of ours (a protection domain's locator, say): there are none yet */
		if (qrtr_lookups++ < 16) {
			printf("adsp: qrtr: the DSP looks for service %u (%#x), instance %u: nobody here offers it\n", control->words[0],
			    control->words[0], control->words[1]);
		}
		break;
	case QRTR_BYE:
		printf("adsp: qrtr: BYE from node %u\n", header->from_node);
		bzero(qrtr_servers, sizeof(qrtr_servers));
		break;
	default:
		break;
	}
}

static void
qrtr_input(const uint8_t *data, uint32_t length)
{
	struct qrtr_header header;
	uint32_t at;

	if (length >= sizeof(header) && data[0] == 1) {
		memcpy(&header, data, sizeof(header));
		at = sizeof(header);
	} else if (length >= 16 && data[0] == 3) {
		bzero(&header, sizeof(header));
		header.type = data[1];
		header.confirm = data[2] & 1;
		memcpy(&header.size, data + 4, 4);
		header.from_node = (uint32_t)(data[8] | data[9] << 8);
		header.from_port = (uint32_t)(data[10] | data[11] << 8);
		header.to_node = (uint32_t)(data[12] | data[13] << 8);
		header.to_port = (uint32_t)(data[14] | data[15] << 8);
		header.from_port = header.from_port == 0xfffe ? QRTR_CONTROL : header.from_port;
		header.to_port = header.to_port == 0xfffe ? QRTR_CONTROL : header.to_port;
		at = 16 + data[3];
	} else {
		printf("adsp: qrtr: %u bytes that are no datagram (they begin %#x)\n", length, length ? data[0] : 0);
		return;
	}
	if (header.size == 0 || at + header.size > length) {
		printf("adsp: qrtr: a datagram of %u bytes in a message of %u: dropped\n", header.size, length);
		return;
	}
	qrtr_in++;
	if (qrtr_peer == 0) {
		qrtr_peer = header.from_node;
	}
	if (header.type == QRTR_RESUME_TX) {
		return;
	}
	if (header.confirm) {
		struct qrtr_control resume = { .command = QRTR_RESUME_TX, .words = { header.to_node, header.to_port } };

		qrtr_out_packet(QRTR_RESUME_TX, header.to_port, header.from_node, header.from_port, &resume, sizeof(resume));
	}
	if (header.to_port == QRTR_CONTROL || header.type == QRTR_HELLO || header.type == QRTR_BYE ||
	    header.type == QRTR_NEW_SERVER || header.type == QRTR_DEL_SERVER || header.type == QRTR_NEW_LOOKUP) {
		struct qrtr_control control = { 0 };

		memcpy(&control, data + at, header.size < sizeof(control) ? header.size : sizeof(control));
		qrtr_control(&header, &control);
		return;
	}
	if (header.to_port == QMI_OUR_PORT && header.type == QRTR_DATA) {
		qmi_input(data + at, header.size);
		return;
	}
	if (header.type == QRTR_DATA && header.to_port >= SSC_PORT_BASE && header.to_port < SSC_PORT_BASE + SSC_PORTS) {
		ssc_input(header.to_port, data + at, header.size);
		return;
	}
	printf("adsp: qrtr: a datagram of %u bytes from node %u port %u to our port %u: nobody here listens there\n", header.size,
	    header.from_node, header.from_port, header.to_port);
}

/*
 * ---- QMI, ours: a client on our port QMI_OUR_PORT, one question at a time. A message: its kind (0 a request, 2 an
 * answer, 4 an indication), a transaction (two bytes), its id (two), its length (two), then its fields, each a type
 * (one byte), a length (two) and the value. (Linux: drivers/soc/qcom/qmi_encdec.c.)
 */
static struct {
	volatile bool answered;
	uint8_t kind;
	uint16_t transaction, id;
	uint32_t length;
	uint8_t fields[512];
} qmi;

static void
qmi_input(const uint8_t *data, uint32_t length)
{
	if (length < 7) {
		return;
	}
	qmi.kind = data[0];
	qmi.transaction = (uint16_t)(data[1] | data[2] << 8);
	qmi.id = (uint16_t)(data[3] | data[4] << 8);
	qmi.length = MIN((uint32_t)(data[5] | data[6] << 8), MIN(length - 7, (uint32_t)sizeof(qmi.fields)));
	memcpy(qmi.fields, data + 7, qmi.length);
	printf("adsp: qmi: in: kind %u, transaction %u, message %#x, %u bytes of fields\n", qmi.kind, qmi.transaction, qmi.id,
	    qmi.length);
	if (qmi.kind == 2) {
		qmi.answered = true;
	}
}

/* a field of the last answer: where its value is, and its length; NULL if it has none of that type */
static const uint8_t *
qmi_field(uint8_t type, uint16_t *length)
{
	for (uint32_t at = 0; at + 3 <= qmi.length;) {
		uint16_t n = (uint16_t)(qmi.fields[at + 1] | qmi.fields[at + 2] << 8);

		if (at + 3 + n > qmi.length) {
			break;
		}
		if (qmi.fields[at] == type) {
			*length = n;
			return qmi.fields + at + 3;
		}
		at += 3u + n;
	}
	return NULL;
}

/*
 * The service registry's notifier (QMI service 0x42, which the DSP serves): is that protection domain up? Linux's
 * pdr_interface.c asks it so -- SERVREG_REGISTER_LISTENER (0x20): field 1 "enable" (1), field 2 the domain's path as a
 * string (its bytes alone, at the top level); the answer has the result in field 2 (two shorts) and the state in
 * field 0x10: 0x1fffffff up, 0x0fffffff down, 0x2fffffff about to go down, 0x7fffffff not yet known.
 */
#define QMI_SERVREG_NOTIFIER            0x42
#define QMI_SERVREG_REGISTER_LISTENER   0x20

static bool
servreg_state(const char *path, uint32_t *state)
{
	uint8_t message[7 + 4 + 3 + 64];
	uint32_t node = 0, port = 0, n = (uint32_t)strlen(path);
	static uint16_t transaction = 1;
	uint16_t length = 0;
	const uint8_t *value;

	for (unsigned i = 0; i < sizeof(qrtr_servers) / sizeof(qrtr_servers[0]); i++) {
		if (qrtr_servers[i].there && qrtr_servers[i].service == QMI_SERVREG_NOTIFIER) {
			node = qrtr_servers[i].node;
			port = qrtr_servers[i].port;
		}
	}
	if (node == 0 || n > 64) {
		printf("adsp: %u: no service registry notifier (QMI service 0x42) heard of\n", step);
		return false;
	}
	/* the header, then field 1 (enable) and field 2 (the path) */
	message[0] = 0;
	message[1] = (uint8_t)transaction;
	message[2] = (uint8_t)(transaction >> 8);
	message[3] = QMI_SERVREG_REGISTER_LISTENER;
	message[4] = 0;
	message[5] = (uint8_t)(4 + 3 + n);
	message[6] = 0;
	message[7] = 0x01;
	message[8] = 1;
	message[9] = 0;
	message[10] = 1;
	message[11] = 0x02;
	message[12] = (uint8_t)n;
	message[13] = 0;
	memcpy(message + 14, path, n);
	transaction++;
	qmi.answered = false;
	if (qrtr_out_packet(QRTR_DATA, QMI_OUR_PORT, node, port, message, 14 + n) != 0) {
		printf("adsp: %u: the question to the service registry was not sent\n", step);
		return false;
	}
	for (unsigned ms = 0; ms < 1000 && !qmi.answered; ms++) {
		sleep_ms(1);
	}
	if (!qmi.answered || qmi.id != QMI_SERVREG_REGISTER_LISTENER) {
		printf("adsp: %u: the service registry (node %u port %u) gave no answer about \"%s\"\n", step, node, port, path);
		return false;
	}
	value = qmi_field(0x02, &length);
	printf("adsp: %u: the service registry about \"%s\": result %u, error %u\n", step, path,
	    value != NULL && length >= 4 ? value[0] | value[1] << 8 : 0xffff, value != NULL && length >= 4 ? value[2] | value[3] << 8 : 0xffff);
	value = qmi_field(0x10, &length);
	if (value == NULL || length < 4) {
		printf("adsp: %u: ... and no state\n", step);
		return false;
	}
	*state = value[0] | value[1] << 8 | value[2] << 16 | (uint32_t)value[3] << 24;
	return true;
}

/* ---- APR: the audio services' protocol, on the channel apr_audio_svc ------------------------------------- */

/*
 * What Android's audio drivers say to the DSP's audio services (Linux: drivers/soc/qcom/apr.c,
 * include/linux/soc/qcom/apr.h; Android's q6core.c): a packet of a header of eight words -- a
 * word of kind, header length and version and the packet's length, who it is from and to (a
 * service, a domain, a port each: we are domain 5, the DSP 4), a token the answer carries back,
 * an opcode -- and what the opcode takes. The DSP's core service (3) answers whether the audio
 * services are up (AVCS_CMD_ADSP_EVENT_GET_STATE, which Android asks again and again after the DSP
 * has started, until the answer is 1) and which services it has and in which versions.
 */
#define APR_DOMAIN_ADSP                 4
#define APR_DOMAIN_APPS                 5
#define APR_SVC_ADSP_CORE               3
#define APR_MSG_TYPE_SEQ_CMD            2
#define APR_HDR_FIELD(type, bytes)      ((uint16_t)((type) << 8 | ((bytes) / 4) << 4))      /* version 0 */
#define APR_BASIC_RSP_RESULT            0x000110e8u
#define AVCS_GET_VERSIONS               0x00012905u
#define AVCS_GET_VERSIONS_RSP           0x00012906u
#define AVCS_CMD_ADSP_EVENT_GET_STATE   0x0001290cu
#define AVCS_CMDRSP_ADSP_EVENT_GET_STATE 0x0001290du

struct apr_header {
	uint16_t field, size;
	uint8_t from_service, from_domain;
	uint16_t from_port;
	uint8_t to_service, to_domain;
	uint16_t to_port;
	uint32_t token, opcode;
};

static struct {
	uint32_t opcode, token, length;
	uint32_t words[64];
	volatile bool there;
} apr_answer;
static uint32_t apr_in, apr_out, apr_next_token = 1;
static bool audio_up;                   /* the core service has said that the audio services are up (step 11) */
static uint32_t apr_waited_for;         /* the token a question waits for the answer to; 0: none */
static hakios_apr_events_t apr_events; /* the sound's (hakios.sound.c): what nobody waits for */
static hakios_apr_events_t apr_events_second;  /* the microphones' (hakios.mic.c) */
static LCK_MTX_DECLARE(apr_lock, &adsp_lock_group);     /* one question at a time */

/* A packet from the DSP's audio services. From the link's thread. */
static void
apr_input(const uint8_t *data, uint32_t length)
{
	struct apr_header header;
	uint32_t header_length, payload;

	if (length < sizeof(header)) {
		printf("adsp: apr: %u bytes, no APR packet\n", length);
		return;
	}
	memcpy(&header, data, sizeof(header));
	header_length = ((header.field >> 4) & 0xf) * 4;
	if (header_length < sizeof(header) || header_length > length) {
		printf("adsp: apr: a header of %u bytes in a packet of %u: dropped\n", header_length, length);
		return;
	}
	payload = (header.size < length ? header.size : length) - header_length;
	apr_in++;
	if (header.token != apr_waited_for || apr_waited_for == 0) {
		hakios_apr_events_t events = apr_events;
		uint32_t words[64];

		bzero(words, sizeof(words));
		memcpy(words, data + header_length, payload < sizeof(words) ? payload : sizeof(words));
		if (events != NULL && events(header.from_service, header.from_port, header.opcode, header.token, words,
		    payload < sizeof(words) ? payload : sizeof(words))) {
			return;
		}
		events = apr_events_second;
		if (events != NULL && events(header.from_service, header.from_port, header.opcode, header.token, words,
		    payload < sizeof(words) ? payload : sizeof(words))) {
			return;
		}
	}
	if (apr_in <= 40) {
		uint32_t w[4] = { 0, 0, 0, 0 };

		memcpy(w, data + header_length, payload < sizeof(w) ? payload : sizeof(w));
		printf("adsp: apr: < from service %u of domain %u (port %u) to %u of %u (port %u): opcode %#x, token %u, %u bytes: %#x %#x "
		    "%#x %#x\n", header.from_service, header.from_domain, header.from_port, header.to_service, header.to_domain,
		    header.to_port, header.opcode, header.token, payload, w[0], w[1], w[2], w[3]);
	}
	bzero(apr_answer.words, sizeof(apr_answer.words));
	memcpy(apr_answer.words, data + header_length, payload < sizeof(apr_answer.words) ? payload : sizeof(apr_answer.words));
	apr_answer.length = payload;
	apr_answer.opcode = header.opcode;
	apr_answer.token = header.token;
	apr_answer.there = true;
}

/*
 * A command to one of the DSP's services (and its answer waited for, with ms): true when it was
 * sent and, if waited for, answered; the answer is in apr_answer and, if asked for, in *answer.
 * The port is the service's own numbering of what the command is for (ASM: session << 8 | stream).
 */
bool
hakios_sm8850_adsp_apr(uint8_t service, uint16_t port, uint32_t token, uint32_t opcode, const void *payload, uint32_t length,
    uint32_t ms, struct hakios_apr_answer *answer)
{
	uint8_t packet[sizeof(struct apr_header) + 256];
	struct apr_header *header = (struct apr_header *)packet;
	bool answered = false;
	int error;

	if (length > sizeof(packet) - sizeof(*header) || !glink.channel[CHANNEL_APR].open) {
		return false;
	}
	bzero(packet, sizeof(packet));
	header->field = APR_HDR_FIELD(APR_MSG_TYPE_SEQ_CMD, sizeof(*header));
	header->size = (uint16_t)(sizeof(*header) + length);
	header->from_service = service;
	header->from_domain = APR_DOMAIN_APPS;
	header->from_port = port;
	header->to_service = service;
	header->to_domain = APR_DOMAIN_ADSP;
	header->to_port = port;
	header->opcode = opcode;
	if (length != 0) {
		memcpy(packet + sizeof(*header), payload, length);
	}
	if (ms == 0) {
		/* (sent and not waited for: what comes back is the events' handler's) */
		header->token = token;
		error = glink_send(&glink.channel[CHANNEL_APR], packet, (uint32_t)sizeof(*header) + length);
		apr_out += error == 0;
		return error == 0;
	}
	lck_mtx_lock(&apr_lock);
	if (token == 0) {
		token = apr_next_token++;
		if (apr_next_token >= 0x01000000u) {
			apr_next_token = 1;
		}
	}
	header->token = token;
	apr_answer.there = false;
	apr_waited_for = token;
	error = glink_send(&glink.channel[CHANNEL_APR], packet, (uint32_t)sizeof(*header) + length);
	if (error != 0) {
		printf("adsp: apr: > opcode %#x to service %u: NOT SENT (%d)\n", opcode, service, error);
	} else {
		apr_out++;
		for (uint32_t waited = 0; waited < ms && !answered; waited++) {
			if (apr_answer.there && apr_answer.token == token) {
				answered = true;
				if (answer != NULL) {
					answer->opcode = apr_answer.opcode;
					answer->token = apr_answer.token;
					answer->length = apr_answer.length;
					memcpy(answer->words, apr_answer.words, sizeof(answer->words));
				}
				break;
			}
			sleep_ms(1);
		}
	}
	apr_waited_for = 0;
	lck_mtx_unlock(&apr_lock);
	return answered;
}

void
hakios_sm8850_adsp_apr_events(hakios_apr_events_t handler)
{
	apr_events = handler;
}

void
hakios_sm8850_adsp_apr_events_second(hakios_apr_events_t handler)
{
	apr_events_second = handler;
}

/* A command to one of the DSP's services, and its answer waited for: true, and the answer in apr_answer, if it came. */
static bool
apr_ask(uint8_t service, uint32_t opcode, const void *payload, uint32_t length, uint32_t ms)
{
	return hakios_sm8850_adsp_apr(service, 0, 0, opcode, payload, length, ms, NULL);
}

/* ---- the battery manager, on the channel PMIC_RTR_ADSP_APPS ------------------------------------------ */

/*
 * On this SoC the audio DSP also runs the battery's and the charger's management -- the fuel gauge,
 * the charging -- and the operating system only asks it how things are: Android's
 * qti_battery_charger.c, Linux's qcom_battmgr.c over pmic_glink.c, on the channel PMIC_RTR_ADSP_APPS
 * that the DSP opens. A message is a header (owner 32778, the battery manager; type 1, request and
 * answer, or 2, a notice; an opcode) and its words; a property is asked for with opcode 0x30 (the
 * battery's) or 0x32 (the USB port's), the battery's number (0), the property's number and a word
 * that a get does not use, and is answered with the property's number, its value and a result (0:
 * good). Only gets are sent from here: nothing is set, no limit, no current, no notice asked for.
 * With adsp=1 (battmgr=0: not) it is asked every BATTMGR_SECONDS while the DSP runs, and what it says
 * goes to bsd/dev/hakios.battery.c (hakios_battery_report()), and from there to the power source
 * that iOS reads (iokit/Kernel/hakios.battery.cpp). battmgr=2: every property once, for the log.
 * Units: capacity in hundredths of a percent, voltage in uV, current in uA (more than 0 while the
 * battery takes charge), the temperature in hundredths of a degree, charges in uAh.
 * The properties' numbers are this phone's firmware's, read with battmgr=2 and checked against what
 * Android shows at the same moment (dumpsys battery, /sys/class/power_supply/battery): up to 9 they
 * are those of Linux's qcom_battmgr.c (sm8350), from there on one more property comes before the
 * temperature, so the temperature is 13, not 12, and the charge counter, the cycles, the designed and
 * the learnt full charge are 15 to 18.
 */
#define BATTMGR_OWNER           32778
#define BATTMGR_REQUEST         1
#define BATTMGR_NOTICE          2
#define BATTMGR_BATTERY_GET     0x30
#define BATTMGR_USB_GET         0x32
#define BATT_STATUS             0               /* Linux's POWER_SUPPLY_STATUS_*: 1 charging, 2 discharging, 3 not charging, 4 full */
#define BATT_HEALTH             1
#define BATT_PRESENT            2
#define BATT_CAPACITY           4
#define BATT_VOLT_NOW           7
#define BATT_CURR_NOW           9
#define BATT_TEMP               13              /* hundredths of a degree: 3900 when Android says 39.0 */
#define BATT_CHG_COUNTER        15              /* the charge in the battery now, uAh */
#define BATT_CYCLE_COUNT        16
#define BATT_CHG_FULL_DESIGN    17              /* 5000000 uAh */
#define BATT_CHG_FULL           18              /* the full charge as the fuel gauge has learnt it, uAh */
#define USB_VOLT_NOW            1               /* uV */
#define USB_CURR_NOW            3               /* uA, what the port gives */
#define USB_TYPE                6               /* Linux's POWER_SUPPLY_USB_TYPE_*: 1 here, a computer's port */
#define USB_ONLINE              0
#define BATTMGR_SECONDS         10

struct battmgr_message {
	uint32_t owner, type, opcode;
	uint32_t words[3];                      /* asked: battery, property, value; answered: property, value, result */
};

static struct {
	volatile uint32_t answers, notices;
	uint32_t opcode, property, value, result, length;
	bool wanted;
	volatile bool runs;
} battmgr;

static void
battmgr_input(const uint8_t *data, uint32_t length)
{
	struct battmgr_message m;

	bzero(&m, sizeof(m));
	memcpy(&m, data, length < sizeof(m) ? length : sizeof(m));
	if (m.owner != BATTMGR_OWNER || length < 12) {
		printf("adsp: battmgr: < %u bytes of owner %u, type %u, opcode %#x: not the battery manager's\n", length, m.owner,
		    m.type, m.opcode);
		return;
	}
	if (m.type == BATTMGR_NOTICE) {
		if (battmgr.notices++ < 8) {
			tell("adsp: battmgr: < a notice, opcode %#x, %u bytes (%#x %#x %#x)\n", m.opcode, length, m.words[0], m.words[1],
			    m.words[2]);
		}
		return;
	}
	battmgr.opcode = m.opcode;
	battmgr.property = m.words[0];
	battmgr.value = m.words[1];
	battmgr.result = m.words[2];
	battmgr.length = length;
	os_atomic_inc(&battmgr.answers, release);
}

/* One property asked for and its answer waited for (a second at most); one thread asks at a time (battmgr_thread). */
static bool
battmgr_get(uint32_t opcode, uint32_t property, uint32_t *value)
{
	struct battmgr_message q = { BATTMGR_OWNER, BATTMGR_REQUEST, opcode, { 0, property, 0 } };
	uint32_t before = os_atomic_load(&battmgr.answers, acquire);

	if (glink_send(&glink.channel[CHANNEL_PMIC], &q, sizeof(q)) != 0) {
		return false;
	}
	for (unsigned ms = 0; ms < 1000; ms++) {
		if (os_atomic_load(&battmgr.answers, acquire) != before) {
			if (battmgr.opcode != opcode || battmgr.property != property || battmgr.length < sizeof(struct battmgr_message)) {
				before = battmgr.answers;       /* (somebody else's answer: wait on) */
				continue;
			}
			if (battmgr.result != 0) {
				return false;
			}
			*value = battmgr.value;
			return true;
		}
		sleep_ms(1);
	}
	return false;
}

static void
battmgr_thread(__unused void *parameter, __unused wait_result_t result)
{
	battmgr.runs = true;
	for (unsigned ms = 0; ms < 15000 && battmgr.wanted && !glink.channel[CHANNEL_PMIC].open; ms += 10) {
		sleep_ms(10);
	}
	if (!glink.channel[CHANNEL_PMIC].open) {
		tell("adsp: battmgr: the DSP has not opened PMIC_RTR_ADSP_APPS: nothing is asked\n");
		battmgr.runs = false;
		thread_terminate(current_thread());
	}
	{
		/* boot-arg battmgr=2: every property once, for the log (which number is which on this phone's firmware) */
		uint32_t mode = 1;

		PE_parse_boot_argn("battmgr", &mode, sizeof(mode));
		for (uint32_t p = 0; mode == 2 && p < 32; p++) {
			uint32_t v = 0;
			bool ok = battmgr_get(BATTMGR_BATTERY_GET, p, &v);

			tell("adsp: battmgr: battery property %u: %s %u (%d)\n", p, ok ? "" : "NO ANSWER", v, (int)v);
		}
		for (uint32_t p = 0; mode == 2 && p < 12; p++) {
			uint32_t v = 0;
			bool ok = battmgr_get(BATTMGR_USB_GET, p, &v);

			tell("adsp: battmgr: USB property %u: %s %u (%d)\n", p, ok ? "" : "NO ANSWER", v, (int)v);
		}
	}
	for (unsigned round = 0; battmgr.wanted && glink.up && glink.channel[CHANNEL_PMIC].open; round++) {
		struct hakios_battery_state b = { .size = sizeof(b) };
		uint32_t capacity = 0, status = 0, present = 0, volt = 0, curr = 0, temp = 0, usb = 0;
		uint32_t usb_type = 0, usb_volt = 0, usb_curr = 0, charge = 0;
		static uint32_t full, design, cycles;
		bool good = battmgr_get(BATTMGR_BATTERY_GET, BATT_CAPACITY, &capacity) &&
		    battmgr_get(BATTMGR_BATTERY_GET, BATT_STATUS, &status) &&
		    battmgr_get(BATTMGR_BATTERY_GET, BATT_PRESENT, &present) &&
		    battmgr_get(BATTMGR_BATTERY_GET, BATT_VOLT_NOW, &volt) &&
		    battmgr_get(BATTMGR_BATTERY_GET, BATT_CURR_NOW, &curr) &&
		    battmgr_get(BATTMGR_BATTERY_GET, BATT_TEMP, &temp) &&
		    battmgr_get(BATTMGR_USB_GET, USB_ONLINE, &usb);

		if (good) {
			/* (what may be missing without harm, and the capacities and the cycles only now and then: they hardly change) */
			(void)battmgr_get(BATTMGR_BATTERY_GET, BATT_CHG_COUNTER, &charge);
			if (usb) {
				(void)battmgr_get(BATTMGR_USB_GET, USB_TYPE, &usb_type);
				(void)battmgr_get(BATTMGR_USB_GET, USB_VOLT_NOW, &usb_volt);
				(void)battmgr_get(BATTMGR_USB_GET, USB_CURR_NOW, &usb_curr);
			}
			if (round % 30 == 0 || full == 0) {
				(void)battmgr_get(BATTMGR_BATTERY_GET, BATT_CHG_FULL, &full);
				(void)battmgr_get(BATTMGR_BATTERY_GET, BATT_CHG_FULL_DESIGN, &design);
				(void)battmgr_get(BATTMGR_BATTERY_GET, BATT_CYCLE_COUNT, &cycles);
			}
			b.percent_hundredths = (int32_t)capacity;
			b.voltage_uv = (int32_t)volt;
			b.current_ua = (int32_t)curr;
			b.temperature_hundredths = (int32_t)temp;
			b.present = present != 0;
			b.external = usb != 0;
			b.status = (int32_t)status;
			b.charge_uah = (int32_t)charge;
			b.full_uah = (int32_t)full;
			b.design_uah = (int32_t)design;
			b.cycles = (int32_t)cycles;
			b.usb_type = (int32_t)usb_type;
			b.usb_voltage_uv = (int32_t)usb_volt;
			b.usb_current_ua = (int32_t)usb_curr;
			hakios_battery_report(&b);
		}
		if (round < 3 || round % 6 == 0 || !good) {
			tell("adsp: battmgr: %s capacity %u (hundredths of a percent), status %u, present %u, %d uV, %d uA, temperature %d "
			    "(hundredths of a degree), charge %u uAh, USB online %u (type %u, %u uV, %u uA)\n",
			    good ? "the DSP says:" : "NO ANSWER to all of", capacity, status, present, (int)volt, (int)curr, (int)temp,
			    charge, usb, usb_type, usb_volt, usb_curr);
			if (round % 30 == 0 && good) {
				tell("adsp: battmgr: full charge %u uAh, as designed %u uAh, %u cycles\n", full, design, cycles);
			}
		}
		for (unsigned ms = 0; ms < BATTMGR_SECONDS * 1000 && battmgr.wanted && glink.up; ms += 50) {
			sleep_ms(50);
		}
	}
	battmgr.runs = false;
	thread_terminate(current_thread());
}

static void
battmgr_start(void)
{
	thread_t thread;

	uint32_t wanted = 1;            /* (on with adsp=1 unless battmgr=0) */

	PE_parse_boot_argn("battmgr", &wanted, sizeof(wanted));
	if (wanted == 0 || battmgr.runs) {
		return;
	}
	if (option("battery")) {
		/* (the loader's way, through Qualcomm's UEFI charger drivers: one way to the battery at a time) */
		tell("adsp: battmgr: not with battery=1: the battery is asked about the loader's way\n");
		return;
	}
	battmgr.wanted = true;
	if (kernel_thread_start(battmgr_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}

static void
battmgr_stop(void)
{
	battmgr.wanted = false;
	for (unsigned ms = 0; ms < 2000 && battmgr.runs; ms++) {
		sleep_ms(1);
	}
}

/* ---- the link's thread ----------------------------------------------------------------------------- */

static volatile bool link_wanted, link_runs;

static void
link_thread(__unused void *parameter, __unused wait_result_t result)
{
	struct smp2p words, last;
	struct glink_packet *packet;
	bool gave_up = false;

	unsigned idle = 0;
	uint32_t kicked = link_kick, rang;

	bzero(&last, sizeof(last));
	dsp_words(&last);
	(void)PE_parse_boot_argn("link_idle_us", &link_idle_us, sizeof(link_idle_us));
	while (link_wanted) {
		/* (12-07) every millisecond while busy, every link_idle_us when quiet, woken by a sender either way */
		if (idle < LINK_IDLE_ROUNDS || link_idle_us <= 1000 || link_kick != kicked) {
			sleep_us(1000);
		} else {
			assert_wait_timeout((event_t)&link_kick, THREAD_UNINT, link_idle_us, NSEC_PER_USEC);
			if (link_kick == kicked) {
				(void)thread_block(THREAD_CONTINUE_NULL);
			} else {
				clear_wait(current_thread(), THREAD_AWAKENED);
			}
		}
		idle++;
		if (link_kick != kicked) {
			kicked = link_kick;
			idle = 0;
		}
		rang = doorbell.glink + doorbell.smp2p;
		doorbells();
		if (doorbell.glink + doorbell.smp2p != rang) {
			idle = 0;
		}
		if (dsp_words(&words) && memcmp(&words, &last, sizeof(words)) != 0) {
			idle = 0;
			last = words;
			dsp_listen(&words);
			if ((dsp_state(&words) & DSP_FATAL) && !gave_up) {
				gave_up = true;
				printf("adsp: link: THE AUDIO DSP SAYS IT HAS GIVEN UP (\"slave-kernel\" = %#x)\n", dsp_state(&words));
				show_crash_reason();
			}
		}
		for (;;) {
			unsigned from = CHANNELS;

			lck_mtx_lock(&glink_lock);
			glink_pump();
			packet = NULL;
			for (unsigned c = 0; c < CHANNELS && packet == NULL; c++) {
				struct glink_channel *channel = &glink.channel[c];

				if ((packet = channel->first) != NULL) {
					channel->first = packet->next;
					channel->last = channel->first == NULL ? NULL : channel->last;
					from = c;
				}
			}
			lck_mtx_unlock(&glink_lock);
			if (packet == NULL) {
				break;
			}
			idle = 0;
			if (from == CHANNEL_QRTR) {
				qrtr_input(packet->data, packet->length);
			} else if (from == CHANNEL_PMIC) {
				battmgr_input(packet->data, packet->length);
			} else if (from == CHANNEL_GPR) {
				gpr_input(packet->data, packet->length);
			} else if (from == CHANNEL_FASTRPC) {
				frpc_input(packet->data, packet->length);
			} else {
				apr_input(packet->data, packet->length);
			}
			kfree_data(packet, sizeof(*packet) + packet->length);
		}
	}
	link_runs = false;
	thread_terminate(current_thread());
}

static void
link_stop(void)
{
	struct glink_packet *packet;

	if (link_runs) {
		link_wanted = false;
		for (unsigned ms = 0; ms < 2000 && link_runs; ms++) {
			sleep_ms(1);
		}
		printf("adsp: link: %s; GLINK said %u and heard %u messages, QRTR sent %u and received %u datagrams, APR %u and %u "
		    "packets; its doorbells heard: GLINK %u, SMP2P %u\n", link_runs ? "THE THREAD DOES NOT END" : "down", glink.said,
		    glink.heard, qrtr_out, qrtr_in, apr_out, apr_in, doorbell.glink, doorbell.smp2p);
	}
	lck_mtx_lock(&glink_lock);
	glink.up = false;
	for (unsigned c = 0; c < CHANNELS; c++) {
		struct glink_channel *channel = &glink.channel[c];

		channel->open = false;
		while ((packet = channel->first) != NULL) {
			channel->first = packet->next;
			kfree_data(packet, sizeof(*packet) + packet->length);
		}
		channel->last = NULL;
	}
	lck_mtx_unlock(&glink_lock);
	bzero(qrtr_servers, sizeof(qrtr_servers));
	qrtr_peer = 0;
}

/* ---- step 8: GLINK's queues, looked at -------------------------------------------------------------- */

static bool
step_queues(void)
{
	struct glink_message message;
	uint32_t head, tail;

	announce("find GLINK's descriptor and the two queues, and read what the audio DSP has put into its own");
	if (!glink_find()) {
		printf("adsp: %u: GLINK's items are not all there, or not of a shape this knows (descriptor %#x, ours %#x of %u bytes, "
		    "the DSP's %#x of %u)\n", step, glink.descriptor, glink.ours, glink.ours_size, glink.theirs, glink.theirs_size);
		return false;
	}
	head = smem_word(glink.descriptor + GLINK_THEIR_HEAD);
	tail = smem_word(glink.descriptor + GLINK_THEIR_TAIL);
	printf("adsp: %u: our queue: %u bytes at %#lx, written to %#x, read by the DSP to %#x; the DSP's: %u bytes at %#lx, written "
	    "to %#x, read by us to %#x\n", step, glink.ours_size, SMEM_PHYS + glink.ours, smem_word(glink.descriptor + GLINK_OUR_HEAD),
	    smem_word(glink.descriptor + GLINK_OUR_TAIL), glink.theirs_size, SMEM_PHYS + glink.theirs, head, tail);
	for (uint32_t at = 0, shown = 0; at + sizeof(message) <= head && head < glink.theirs_size && tail == 0 && shown < 8; shown++) {
		char name[33] = "";
		uint32_t length = sizeof(message);

		glink_peek(&message, at, sizeof(message));
		if (message.command == GLINK_OPEN) {
			glink_peek(name, at + 8, message.param2 < 32 ? message.param2 : 32);
			length += message.param2;
		}
		printf("adsp: %u:   in the DSP's queue at %#x: %s %u %#x %s\n", step, at, glink_name(message.command), message.param1,
		    message.param2, name);
		if (message.command != GLINK_VERSION && message.command != GLINK_OPEN) {
			break;
		}
		at += (length + 7) & ~7u;
	}
	return true;
}

/* ---- step 9: GLINK, spoken -------------------------------------------------------------------------- */

static bool
step_link(void)
{
	thread_t thread;
	uint64_t began;

	if (!dsp_started || glink.descriptor == 0) {
		return false;
	}
	announce("take up GLINK with the audio DSP: our version, then whatever its messages call for; a thread of ours listens "
	    "from here on, every millisecond");
	snprintf(last_write, sizeof(last_write), "step %u took up GLINK", step);
	lck_mtx_lock(&glink_lock);
	glink.features = GLINK_INTENT_REUSE;
	glink.agreed = glink.broken = false;
	glink.said = glink.heard = 0;
	for (unsigned c = 0; c < CHANNELS; c++) {
		struct glink_channel *channel = &glink.channel[c];

		channel->asked = channel->acknowledged = channel->open = false;
		channel->theirs = channel->our_intent_count = 0;
		bzero(channel->their_intents, sizeof(channel->their_intents));
	}
	apr_in = apr_out = 0;
	audio_up = false;
	bzero(glink.others, sizeof(glink.others));
	glink.trace = 60;
	glink.up = true;
	qrtr_hellos = qrtr_in = qrtr_out = qrtr_lookups = 0;
	doorbell.since = began = now_us();
	glink_say(GLINK_VERSION, GLINK_VERSION_1, glink.features, NULL, 0);
	lck_mtx_unlock(&glink_lock);
	link_wanted = link_runs = true;
	if (kernel_thread_start(link_thread, NULL, &thread) != KERN_SUCCESS) {
		link_wanted = link_runs = false;
		printf("adsp: %u: no thread\n", step);
		return false;
	}
	thread_deallocate(thread);
	for (unsigned ms = 0; ms < 5000 && !glink.channel[CHANNEL_QRTR].open && !glink.broken; ms++) {
		sleep_ms(1);
	}
	sleep_ms(50);
	if (popsicle && glink.agreed) {
		/* "adsp_apps" (GPR): opened from our side, the name padded to eight bytes as GLINK has it */
		struct glink_channel *gpr_channel = &glink.channel[CHANNEL_GPR];
		char gpr_name[16] = { 0 };
		uint32_t size = (uint32_t)strlen(gpr_channel->name) + 1;

		strlcpy(gpr_name, gpr_channel->name, sizeof(gpr_name));
		lck_mtx_lock(&glink_lock);
		/*
		 * only if the DSP has not opened it first and been answered (it does, early: 2026-10-31 -- and a second open of
		 * ours on top of that answer left QRTR with no services from the DSP in every run that had it)
		 */
		if (!gpr_channel->asked) {
			glink_say(GLINK_OPEN, gpr_channel->ours, size, gpr_name, (size + 7) & ~7u);
			gpr_channel->asked = true;
		}
		lck_mtx_unlock(&glink_lock);
		for (unsigned ms = 0; ms < 3000 && !gpr_channel->open && !glink.broken; ms++) {
			sleep_ms(1);
		}
		printf("adsp: %u: the channel \"adsp_apps\" (GPR), opened from our side: %s (acknowledged %d, the DSP's %u)\n", step,
		    gpr_channel->open ? "OPEN" : "NOT OPEN", gpr_channel->acknowledged, gpr_channel->theirs);
	}
	printf("adsp: %u: %llu ms after our version: versions %s (features %#x); the channel \"IPCRTR\" is %s, \"apr_audio_svc\" %s; "
	    "the DSP also opened \"%s\" \"%s\" \"%s\" \"%s\"\n", step, (now_us() - began) / 1000, glink.agreed ? "agreed" :
	    "NOT AGREED", glink.features, glink.channel[CHANNEL_QRTR].open ? "OPEN" : "NOT OPEN",
	    glink.channel[CHANNEL_APR].open ? "OPEN" : "NOT OPEN", glink.others[0], glink.others[1], glink.others[2], glink.others[3]);
	return glink.channel[CHANNEL_QRTR].open;
}

/* ---- step 10: QRTR ---------------------------------------------------------------------------------- */

static bool
step_qrtr(void)
{
	unsigned services = 0;

	if (!glink.channel[CHANNEL_QRTR].open) {
		return false;
	}
	PE_parse_boot_argn("adsp_listen", &listen_seconds, sizeof(listen_seconds));
	announce("listen to QRTR on the channel: the DSP's hello (answered from the link's thread), and the services it tells of");
	for (unsigned ms = 0; ms < listen_seconds * 1000; ms++) {
		sleep_ms(1);
	}
	for (unsigned i = 0; i < sizeof(qrtr_servers) / sizeof(qrtr_servers[0]); i++) {
		services += qrtr_servers[i].there;
	}
	printf("adsp: %u: after %u s: %s; the DSP is node %u and has told of %u services; it looked for %u of ours; QRTR received %u "
	    "and sent %u datagrams\n", step, listen_seconds, qrtr_hellos ? "HELLO BOTH WAYS" : "NO HELLO FROM THE DSP", qrtr_peer,
	    services, qrtr_lookups, qrtr_in, qrtr_out);
	return qrtr_hellos != 0;
}

/*
 * ---- step 11 on popsicle: GPR (AudioReach's packet router) on "adsp_apps", as Linux's apr.c (gpr) and q6apm.c have
 * it. A packet: a header of six words -- version 0 (bits 3:0), the header's size in words (7:4), the packet's size
 * in bytes (31:8); the destination's domain (ADSP 2) and the source's (APPS 3); source port, destination port, a
 * token, the opcode -- then its payload. The first question is q6apm's: APM_CMD_GET_SPF_STATE to the APM (module
 * instance 1) from port 1, with an APM command header (four words, the payload's size last: 0), answered by
 * APM_CMD_RSP_GET_SPF_STATE whose first word is the framework's state (1: ready).
 */
#define GPR_DOMAIN_ADSP                 2
#define GPR_DOMAIN_APPS                 3
#define GPR_APM_IID                     1
#define APM_CMD_GET_SPF_STATE           0x01001021u
#define APM_CMD_RSP_GET_SPF_STATE       0x02001007u
#define GPR_BASIC_RSP_RESULT            0x02001005u

#define DATA_CMD_RSP_WR_SH_MEM_EP_DATA_BUFFER_DONE      0x05001000u
#define DATA_CMD_RSP_WR_SH_MEM_EP_EOS_RENDERED          0x05001001u
#define DATA_CMD_RSP_WR_SH_MEM_EP_DATA_BUFFER_DONE_V2   0x05001004u     /* (this DSP takes only the V2 buffers) */
#define DATA_CMD_RSP_RD_SH_MEM_EP_DATA_BUFFER_V2        0x05001005u     /* a buffer of the read endpoint filled */

static struct {
	volatile bool answered;
	uint32_t opcode, token, from_port, length, words[64];
	uint32_t in, out;
	volatile uint32_t written, written_bad;  /* the shared memory endpoint's "buffer done" events; those not 0 */
	uint32_t written_status;
	volatile uint64_t written_us;           /* (11-28) when the latest of them came: the DSP's own rate (spk stats) */
	/* the read endpoint's filled buffers (recording): how many, those not 0, the last one's status, address and size */
	volatile uint32_t read, read_bad;
	uint32_t read_status, read_address, read_bytes;
	uint64_t read_total;
	volatile uint32_t awaited;              /* the token of the question waited for: other answers are said, not taken */
} gpr;

static void
gpr_input(const uint8_t *data, uint32_t length)
{
	uint32_t header[6], size;

	if (length < sizeof(header)) {
		return;
	}
	memcpy(header, data, sizeof(header));
	size = (header[0] >> 4 & 0xf) * 4;
	gpr.in++;
	if (size < sizeof(header) || size > length) {
		printf("adsp: gpr: a packet with a header of %u bytes in %u: dropped\n", size, length);
		return;
	}
	if ((header[5] == DATA_CMD_RSP_WR_SH_MEM_EP_DATA_BUFFER_DONE || header[5] == DATA_CMD_RSP_WR_SH_MEM_EP_DATA_BUFFER_DONE_V2) &&
	    length >= size + 16) {
		/* {address low, high, handle, status}: counted, not an answer to the command being waited for */
		uint32_t done[4];

		memcpy(done, data + size, sizeof(done));
		gpr.written_status = done[3];
		gpr.written_bad += done[3] != 0;
		gpr.written_us = now_us();
		__asm__ volatile ("dmb ish" ::: "memory");
		gpr.written++;
		return;
	}
	if (header[5] == DATA_CMD_RSP_RD_SH_MEM_EP_DATA_BUFFER_V2 && length >= size + 20) {
		/* {status, address low, high, handle, data size, offset, timestamp low, high, flags, frames} */
		uint32_t done[5];

		memcpy(done, data + size, sizeof(done));
		gpr.read_status = done[0];
		gpr.read_bad += done[0] != 0;
		gpr.read_address = done[1];
		gpr.read_bytes = done[4];
		gpr.read_total += done[4];
		__asm__ volatile ("dmb ish" ::: "memory");
		gpr.read++;
		return;
	}
	if (gpr.awaited != 0 && header[4] != gpr.awaited) {
		uint32_t w[2] = { 0, 0 };

		memcpy(w, data + size, MIN(length - size, (uint32_t)sizeof(w)));
		tell("adsp: gpr: a late answer (token %#x, not %#x): opcode %#x, %#x %#x\n", header[4], gpr.awaited, header[5], w[0],
		    w[1]);
		return;
	}
	gpr.length = MIN(length - size, (uint32_t)sizeof(gpr.words));
	memcpy(gpr.words, data + size, gpr.length);
	gpr.from_port = header[2];
	gpr.token = header[4];
	gpr.opcode = header[5];
	printf("adsp: gpr: in: opcode %#x from domain %u port %#x to port %#x, token %#x, %u bytes: %#x %#x\n", gpr.opcode,
	    header[1] >> 8 & 0xff, header[2], header[3], gpr.token, length - size, gpr.length >= 4 ? gpr.words[0] : 0,
	    gpr.length >= 8 ? gpr.words[1] : 0);
	gpr.answered = true;
}

/* a packet out, and its answer waited for (ms): true when one came */
static bool
gpr_ask(uint32_t src_port, uint32_t dest_port, uint32_t opcode, const void *payload, uint32_t payload_size, uint32_t ms)
{
	uint8_t *packet;
	uint32_t header[6], size = (uint32_t)sizeof(header) + payload_size;
	static uint32_t token = 0x100;
	int error;

	if (size > 0x4000 || !glink.channel[CHANNEL_GPR].open) {
		return false;
	}
	if ((packet = kalloc_data(size, Z_WAITOK)) == NULL) {
		return false;
	}
	header[0] = 0u | 6u << 4 | size << 8;
	header[1] = GPR_DOMAIN_ADSP | GPR_DOMAIN_APPS << 8;
	header[2] = src_port;
	header[3] = dest_port;
	header[4] = ++token;
	header[5] = opcode;
	memcpy(packet, header, sizeof(header));
	memcpy(packet + sizeof(header), payload, payload_size);
	gpr.awaited = ms != 0 ? token : gpr.awaited;   /* (what is not waited for leaves the question waited for as it is) */
	if (ms != 0) {                  /* (2026-11-12: a data buffer of one thread must not clear the other thread's answer) */
		gpr.answered = false;
	}
	error = glink_send(&glink.channel[CHANNEL_GPR], packet, size);
	kfree_data(packet, size);
	if (error != 0) {
		printf("adsp: gpr: out: opcode %#x of %u bytes NOT SENT (%d)\n", opcode, size, error);
		return false;
	}
	gpr.out++;
	for (uint32_t waited = 0; waited < ms && !gpr.answered; waited++) {
		sleep_ms(1);
	}
	return gpr.answered;
}

/*
 * adsp_graph=1: the speakers' low-latency playback graph opened and closed again (nothing played). The open's
 * payload is what GSL sends for that graph's key vector, from Xiaomi's ACDB (hakios.adsp_graph.h, generated by
 * acdbopen.py): every subgraph's SPF properties, then the links between subgraphs, in band after the APM command
 * header (no shared memory, as mainline's q6apm sends it). The close names the same subgraphs
 * (APM_PARAM_ID_SUB_GRAPH_LIST). Each is answered by GPR_BASIC_RSP_RESULT: the opcode, then the status (0: done).
 */
#include "sm8850_adsp_graph.h"

#define APM_CMD_GRAPH_OPEN              0x01001000u
#define APM_CMD_GRAPH_CLOSE             0x01001004u
#define APM_PARAM_ID_SUB_GRAPH_LIST     0x08001005u

static bool
graph_command(uint32_t src_port, uint32_t opcode, const char *what, const void *params, uint32_t size)
{
	uint32_t *payload = kalloc_data(16 + size, Z_WAITOK | Z_ZERO);
	bool answered;

	if (payload == NULL) {
		return false;
	}
	payload[3] = size;              /* apm_cmd_header: payload address (two words) and handle 0: in band */
	memcpy(payload + 4, params, size);
	answered = gpr_ask(src_port, GPR_APM_IID, opcode, payload, 16 + size, 2000);
	kfree_data(payload, 16 + size);
	if (!answered) {
		tell("adsp: %u: graph: %s (%u bytes): NO ANSWER\n", step, what, size);
		return false;
	}
	if (gpr.opcode != GPR_BASIC_RSP_RESULT || gpr.length < 8 || gpr.words[0] != opcode) {
		tell("adsp: %u: graph: %s: an answer of another kind (opcode %#x, %u bytes: %#x %#x)\n", step, what, gpr.opcode,
		    gpr.length, gpr.length >= 4 ? gpr.words[0] : 0, gpr.length >= 8 ? gpr.words[1] : 0);
		return false;
	}
	tell("adsp: %u: graph: %s (%u bytes): %s (status %#x)\n", step, what, size, gpr.words[1] == 0 ? "DONE" : "REFUSED",
	    gpr.words[1]);
	return gpr.words[1] == 0;
}

#define GRAPH_PARTS     (sizeof(adsp_spk_graph_parts) / sizeof(adsp_spk_graph_parts[0]))

/* the subgraphs of mask (bit n: the graph's part n), with the links between them, opened, then closed */
static bool
graph_open_close(uint32_t src_port, uint32_t mask)
{
	uint32_t open[sizeof(adsp_spk_graph_open) / 4], open_words = 0, list[5 + GRAPH_PARTS + 1] = { GPR_APM_IID,
		APM_PARAM_ID_SUB_GRAPH_LIST, 0, 0, 0 };
	char what[100];
	int at = snprintf(what, sizeof(what), "open");
	bool opened;

	for (unsigned p = 0; p < GRAPH_PARTS; p++) {
		bool wanted = false;

		if (adsp_spk_graph_parts[p].to == 0) {
			if ((wanted = (mask & 1u << p) != 0)) {
				list[5 + list[4]++] = adsp_spk_graph_parts[p].subgraph;
				at += snprintf(what + at, sizeof(what) - (size_t)at, " %#x", adsp_spk_graph_parts[p].subgraph);
			}
		} else {
			unsigned ends = 0;

			for (unsigned q = 0; q < GRAPH_PARTS; q++) {
				ends += adsp_spk_graph_parts[q].to == 0 && (mask & 1u << q) != 0 &&
				    (adsp_spk_graph_parts[q].subgraph == adsp_spk_graph_parts[p].subgraph ||
				    adsp_spk_graph_parts[q].subgraph == adsp_spk_graph_parts[p].to);
			}
			wanted = ends == 2;
		}
		if (wanted) {
			memcpy(open + open_words, adsp_spk_graph_open + adsp_spk_graph_parts[p].at, 4 * adsp_spk_graph_parts[p].words);
			open_words += adsp_spk_graph_parts[p].words;
		}
	}
	list[2] = 4 + 4 * list[4];
	opened = graph_command(src_port, APM_CMD_GRAPH_OPEN, what, open, 4 * open_words);
	if (opened) {
		graph_command(src_port, APM_CMD_GRAPH_CLOSE, "close", list, (16 + list[2] + 7) & ~7u);
	}
	return opened;
}

static void
graph_try(uint32_t src_port)
{
	uint32_t all = 0;

	announce("open the speakers' playback graph (subgraphs from Xiaomi's ACDB) on the APM, each subgraph alone, then all");
	for (unsigned p = 0; p < GRAPH_PARTS; p++) {
		if (adsp_spk_graph_parts[p].to == 0) {
			graph_open_close(src_port, 1u << p);
			all |= 1u << p;
		}
	}
	graph_open_close(src_port, all);
}

/*
 * adsp_play=1: the speakers' graph played, the amplifiers left off (so: silence, but the DSP's "buffer done" events
 * say whether it takes the samples at 48 kHz). What Android's audio stack does for it, in order:
 *   - the TDM interface's pins (TLMM 122 bit clock, 125 frame sync, 123 data out; function 1, 8 mA: the tree's
 *     tdm0_*_active, pinctrl-kaanapali.c);
 *   - the PRM (module instance 2, from our port 7): the LPASS core voted for (PARAM_ID_RSC_HW_CORE, 1), and the
 *     primary TDM's internal bit clock (0x200) at 48000 x 4 slots x 32 bits = 6.144 MHz, attribute 4 (the tree's
 *     qcom,tdm-clk-attribute: invert, couple no) -- as q6prm.c asks;
 *   - our memory for the samples, shown to the DSP through the apps SMMU: the tree's qcom,msm-audio-ion has the
 *     DSP's stream 0x1001 (mask 0x80) and its low four bits in bits 32-35 of every address it is given; a context
 *     bank of ours (80, as touch's and the Wi-Fi's: none of them runs in this test) maps IOVA 0x10000000 on;
 *   - the memory mapped on the APM (APM_CMD_SHARED_MEM_MAP_REGIONS, pool 3, one region), the graph opened, its
 *     calibration and tag data set (adsp_spk_graph_cfg: APM_CMD_SET_CFG), the shared memory endpoint (0x40bd)
 *     told the samples' format (PCM, 48 kHz, 16 bits, two channels), the graph prepared and started;
 *   - adsp_play_secs (default 3, at most 10) of a 1 kHz tone at -20 dBFS, in buffers of 20 ms, four in flight;
 *   - and everything undone, the other way round.
 */
#define APM_CMD_GRAPH_PREPARE           0x01001001u
#define APM_CMD_GRAPH_START             0x01001002u
#define APM_CMD_GRAPH_STOP              0x01001003u
#define APM_CMD_SET_CFG                 0x01001006u
#define APM_CMD_SHARED_MEM_MAP_REGIONS  0x0100100Cu
#define APM_CMD_SHARED_MEM_UNMAP_REGIONS 0x0100100Du
#define APM_CMD_RSP_SHARED_MEM_MAP_REGIONS 0x02001001u
#define DATA_CMD_WR_SH_MEM_EP_DATA_BUFFER_V2 0x0400100Au      /* (V1, 0x04001000, is answered "unsupported", 3) */
#define PARAM_ID_MEDIA_FORMAT           0x0800100Cu
#define PRM_IID                         2u
#define PRM_OUR_PORT                    7u      /* the tree's q6prm reg */
#define PRM_CMD_REQUEST_HW_RSC          0x0100100Fu
#define PRM_CMD_RELEASE_HW_RSC          0x01001010u
#define PRM_CMD_RSP_REQUEST_HW_RSC      0x02001002u
#define PRM_CMD_RSP_RELEASE_HW_RSC      0x02001003u
#define PARAM_ID_RSC_HW_CORE            0x08001032u
#define PARAM_ID_RSC_AUDIO_HW_CLK       0x0800102Cu
#define PRM_HW_CORE_LPASS               1u
#define CLOCK_PRI_TDM_IBIT              0x200u
#define TDM_BIT_CLOCK                   6144000u
#define SPK_WR_EP_IID                   0x40bdu /* MODULE_ID_WR_SHARED_MEM_EP in subgraph 0xb0000023 */

#define PLAY_TLMM_PHYS                  0x0f100000UL
#define PLAY_SMMU_PHYS                  0x15000000UL
#define PLAY_SMMU_BANK                  80u
#define PLAY_IOVA                       0x10000000u
#define PLAY_DSP_ADDRESS                ((uint64_t)PLAY_IOVA | 1ull << 32)      /* stream 0x1001's low bits */
#define PLAY_BYTES                      (64u << 10)
#define PLAY_PERIOD_BYTES               (960u * 4)      /* 20 ms of two 16-bit channels at 48 kHz */
#define PLAY_PERIODS                    (PLAY_BYTES / 4096)     /* a page each */

static const int16_t tone_1khz[48] = {
	0, 428, 848, 1254, 1638, 1995, 2317, 2600, 2838, 3028, 3165, 3249, 3277, 3249, 3165, 3028, 2838, 2600, 2317, 1995,
	1638, 1254, 848, 428, 0, -428, -848, -1254, -1638, -1995, -2317, -2600, -2838, -3028, -3165, -3249, -3277, -3249,
	-3165, -3028, -2838, -2600, -2317, -1995, -1639, -1254, -848, -428,
};

extern void flush_dcache64(addr64_t addr, unsigned count, int phys);

/* the PRM asked for a resource or told to let it go: one parameter of `count` words; true when it says done */
static bool
prm_command(uint32_t opcode, uint32_t param_id, const uint32_t *words, uint32_t count, const char *what)
{
	uint32_t payload[4 + 4 + 8] = { 0 };
	uint32_t size = 16 + 16 + 4 * count;

	payload[3] = 16 + 4 * count;
	payload[4] = PRM_IID;
	payload[5] = param_id;
	payload[6] = 4 * count;
	memcpy(payload + 8, words, 4 * count);
	if (!gpr_ask(PRM_OUR_PORT, PRM_IID, opcode, payload, size, 2000)) {
		tell("adsp: %u: play: the PRM, %s: NO ANSWER\n", step, what);
		return false;
	}
	tell("adsp: %u: play: the PRM, %s: answer %#x, %#x %#x\n", step, what, gpr.opcode, gpr.length >= 4 ? gpr.words[0] : 0,
	    gpr.length >= 8 ? gpr.words[1] : 0);
	return gpr.length >= 8 && gpr.words[1] == 0;
}

/* the match group a stream has (an earlier run's) or can have (the highest free one); groups if none (hakios.pcie.c) */
static uint32_t
play_smmu_group(vm_offset_t smmu, uint32_t groups, uint32_t stream, uint32_t taken)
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

static vm_offset_t play_smmu, play_cb;
static uint32_t play_group = ~0u;
static uint64_t *play_l3;              /* our level-3 table (2 MB from PLAY_IOVA), while the mapping is up */
static bool play_shared;                /* the touch screen's bank shared (hakios_touch_smmu_share), not one of ours */

/* our pages behind PLAY_IOVA for stream 0x1001 (mask 0x80), as hakios.pcie.c's step_dma() sets its bank up */
static bool
play_smmu_on(vm_offset_t memory)
{
	vm_offset_t tpage = 0;
	uint64_t *table, tables;
	uint32_t groups;

	if (kmem_alloc(kernel_map, &tpage, 3 * 4096, KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		return false;
	}
	table = (uint64_t *)tpage;
	tables = kvtophys(tpage);
	table[(PLAY_IOVA >> 30) & 3] = kvtophys(tpage + 0x1000) | 3;
	table[0x200 + ((PLAY_IOVA >> 21) & 0x1ff)] = kvtophys(tpage + 0x2000) | 3;
	for (uint32_t off = 0; off < PLAY_BYTES; off += 0x1000) {
		/* page, attribute 0, read/write, inner shareable, access flag */
		table[0x400 + (((PLAY_IOVA + off) >> 12) & 0x1ff)] = kvtophys(memory + off) | 3 | 1u << 6 | 3u << 8 | 1u << 10;
	}
	play_l3 = table + 0x400;
	flush_dcache64((addr64_t)tpage, 3 * 4096, FALSE);
	settle();
	if (play_smmu == 0) {
		play_smmu = ml_io_map(PLAY_SMMU_PHYS, 0x2000);
		play_cb = ml_io_map(PLAY_SMMU_PHYS + (128 + PLAY_SMMU_BANK) * 0x1000UL, 0x1000);
	}
	groups = rd(play_smmu + 0x20) & 0xff;
	play_group = play_smmu_group(play_smmu, groups, 0x1001, groups);
	if (play_group == groups) {
		tell("adsp: %u: play: the SMMU has no free match group\n", step);
		play_group = ~0u;
		return false;
	}
	/*
	 * With the touch screen's driver running (syna=N), its bank -- the one bank this system is known to give us -- is
	 * shared, not taken over: taking it over left touch dead (2026-10-31, with spk=1 under iOS). Our level-3 table goes
	 * into its tables for our 2 MB, and our stream to its bank. (Touch sets its bank up early; waited for: 30 s.)
	 */
	{
		uint32_t syna = 0, bank = 0;
		bool shared = false;

		/* (12377, 11-24: touch is touchscreen=1 here, not 16.5's syna=N -- without this the speakers took bank 80 from touch
		 * again and touch went dead, FSR 0x402) */
		if ((PE_parse_boot_argn("syna", &syna, sizeof(syna)) && syna != 0) ||
		    (PE_parse_boot_argn("touchscreen", &syna, sizeof(syna)) && syna != 0)) {
			for (unsigned tries = 0; tries < 300 && !(shared = hakios_touch_smmu_share(PLAY_IOVA, kvtophys(tpage + 0x2000),
			    &bank)); tries++) {
				sleep_ms(100);
			}
			if (!shared) {
				tell("adsp: %u: play: the touch screen's SMMU bank is not set up after 30 s: the speakers stay off rather "
				    "than take it from touch\n", step);
				play_group = ~0u;
				return false;
			}
		}
		if (shared) {
			play_shared = true;
			wr(play_smmu + 0xc00 + 4 * play_group, bank);
			wr(play_smmu + 0x800 + 4 * play_group, 1u << 31 | 0x80u << 16 | 0x1001);
			tell("adsp: %u: play: SMMU: stream 0x1001 (mask 0x80) in group %u: SMR %#x, S2CR %#x; the touch screen's bank %u "
			    "shared, our 64 KB at IOVA %#x (the DSP's %#llx)\n", step, play_group, rd(play_smmu + 0x800 + 4 * play_group),
			    rd(play_smmu + 0xc00 + 4 * play_group), bank, PLAY_IOVA, PLAY_DSP_ADDRESS);
			return true;
		}
	}
	/* the bank: stage 1, stage 2 bypassed; 4 KB pages, 32-bit input, walks uncached; faults terminate */
	wr(play_smmu + 0x1000 + 4 * PLAY_SMMU_BANK, 1u << 16 | 3u << 8 | 0xfu << 12 | (PLAY_SMMU_BANK + 1));
	wr(play_smmu + 0x1800 + 4 * PLAY_SMMU_BANK, 1);
	wr(play_cb + 0x000, 0);
	wr(play_cb + 0x010, 7u << 15 | 2);
	wr(play_cb + 0x020, (uint32_t)tables);
	wr(play_cb + 0x024, (uint32_t)(tables >> 32));
	wr(play_cb + 0x030, 32 | 1u << 23);
	wr(play_cb + 0x038, 0x44);
	wr(play_cb + 0x058, 0xffffffff);
	wr(play_cb + 0x618, 0);
	wr(play_cb + 0x7f0, 0);
	for (int i = 0; i < 1000 && (rd(play_cb + 0x7f4) & 1); i++) {
		sleep_us(10);
	}
	wr(play_cb + 0x000, 1u << 0 | 1u << 1 | 1u << 2 | 1u << 5 | 1u << 6);
	wr(play_smmu + 0xc00 + 4 * play_group, PLAY_SMMU_BANK);
	wr(play_smmu + 0x800 + 4 * play_group, 1u << 31 | 0x80u << 16 | 0x1001);
	tell("adsp: %u: play: SMMU: stream 0x1001 (mask 0x80) in group %u: SMR %#x, S2CR %#x; bank %u, our 64 KB at IOVA %#x "
	    "(the DSP's %#llx)\n", step, play_group, rd(play_smmu + 0x800 + 4 * play_group), rd(play_smmu + 0xc00 + 4 * play_group),
	    PLAY_SMMU_BANK, PLAY_IOVA, PLAY_DSP_ADDRESS);
	return true;
}

static void
play_smmu_off(void)
{
	if (play_group == ~0u) {
		return;
	}
	play_l3 = NULL;
	if (play_shared) {
		uint32_t bank;

		/* the group first, then our slot of the touch screen's tables back; its bank is left as it is */
		wr(play_smmu + 0x800 + 4 * play_group, 0);
		wr(play_smmu + 0xc00 + 4 * play_group, 2u << 16);
		hakios_touch_smmu_share(PLAY_IOVA, 0, &bank);
		tell("adsp: %u: play: SMMU: the group let go, the touch screen's bank no longer shared\n", step);
		play_shared = false;
		play_group = ~0u;
		return;
	}
	tell("adsp: %u: play: SMMU: bank %u's fault status %#x, address %#x%08x; the group let go\n", step, PLAY_SMMU_BANK,
	    rd(play_cb + 0x058), rd(play_cb + 0x064), rd(play_cb + 0x060));
	wr(play_smmu + 0x800 + 4 * play_group, 0);
	wr(play_smmu + 0xc00 + 4 * play_group, 2u << 16);
	wr(play_cb + 0x000, 0);
	play_group = ~0u;
}

/* What a playback holds while it runs (play_up() to play_down()): one at a time. */
static struct {
	bool up, core_voted, clocked, opened, started, amps;
	uint32_t src_port, handle, list[5 + GRAPH_PARTS], list_size, old_cfg[4], sent, written0;
	vm_offset_t tlmm, memory;
} playing;

/* bit clock, frame sync, data 0, data 1: the calibration's PARAM_ID_TDM_LANE_CFG (lane mask 2) sends on data 1 */
static const unsigned play_pins[4] = { 122, 125, 123, 124 };

static void play_down(void);

/*
 * Everything up to the first sample: pins, PRM, our memory through the SMMU and on the APM, the graph opened,
 * calibrated, its formats set, prepared and started. amp_gain: the amplifiers set up too (powered down) at that
 * gain (0..20 dB), or ~0u for none. The memory's periods are filled with the tone if `tone', silence otherwise.
 */
static bool
play_up(uint32_t src_port, uint32_t amp_gain, bool tone)
{
	uint32_t core = PRM_HW_CORE_LPASS, subgraphs = 0;

	if (playing.up) {
		return false;
	}
	bzero(&playing, sizeof(playing));
	playing.up = true;
	playing.src_port = src_port;
	playing.list[0] = GPR_APM_IID;
	playing.list[1] = APM_PARAM_ID_SUB_GRAPH_LIST;
	for (unsigned p = 0; p < GRAPH_PARTS; p++) {
		if (adsp_spk_graph_parts[p].to == 0) {
			playing.list[5 + subgraphs++] = adsp_spk_graph_parts[p].subgraph;
		}
	}
	playing.list[4] = subgraphs;
	playing.list[2] = 4 + 4 * subgraphs;
	playing.list_size = (16 + playing.list[2] + 7) & ~7u;

	/* (mapped once per run: io_map's space is not given back, and the speakers' path may come up more than once) */
	{
		static vm_offset_t tlmm;

		if (tlmm == 0) {
			tlmm = ml_io_map(PLAY_TLMM_PHYS, 0x100000);
		}
		playing.tlmm = tlmm;
	}
	for (unsigned i = 0; i < 4; i++) {
		playing.old_cfg[i] = rd(playing.tlmm + 0x1000UL * play_pins[i]);
		wr(playing.tlmm + 0x1000UL * play_pins[i], 1u << 2 | 3u << 6);  /* function 1, 8 mA, no pull */
	}
	tell("adsp: %u: play: TDM pins 122/125/123/124 to function 1 (were %#x %#x %#x %#x)\n", step, playing.old_cfg[0],
	    playing.old_cfg[1], playing.old_cfg[2], playing.old_cfg[3]);

	playing.core_voted = prm_command(PRM_CMD_REQUEST_HW_RSC, PARAM_ID_RSC_HW_CORE, &core, 1, "the LPASS core voted for");
	{
		uint32_t words[5] = { 1, CLOCK_PRI_TDM_IBIT, TDM_BIT_CLOCK, 4, 0 };

		playing.clocked = prm_command(PRM_CMD_REQUEST_HW_RSC, PARAM_ID_RSC_AUDIO_HW_CLK, words, 5,
		    "the primary TDM bit clock at 6.144 MHz");
	}

	/* (the memory is taken once per run and kept: the DSP may still look at it after a stop) */
	static vm_offset_t memory;
	if (memory == 0 &&
	    kmem_alloc(kernel_map, &memory, PLAY_BYTES, KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		memory = 0;
		tell("adsp: %u: play: no memory\n", step);
		goto fail;
	}
	playing.memory = memory;
	/* every period the tone, whole cycles (20 ms = 20 of them), both channels; or silence */
	for (uint32_t period = 0; period < PLAY_PERIODS; period++) {
		int16_t *s = (int16_t *)(memory + 4096 * period);

		for (uint32_t f = 0; f < 960; f++) {
			s[2 * f] = s[2 * f + 1] = tone ? tone_1khz[f % 48] : 0;
		}
	}
	flush_dcache64((addr64_t)memory, PLAY_BYTES, FALSE);
	settle();
	if (!play_smmu_on(memory)) {
		goto fail;
	}
	{
		uint32_t map[5] = { 3u | 1u << 16, 0, (uint32_t)PLAY_DSP_ADDRESS, (uint32_t)(PLAY_DSP_ADDRESS >> 32), PLAY_BYTES };

		if (!gpr_ask(src_port, GPR_APM_IID, APM_CMD_SHARED_MEM_MAP_REGIONS, map, sizeof(map), 2000) ||
		    gpr.opcode != APM_CMD_RSP_SHARED_MEM_MAP_REGIONS || gpr.length < 4) {
			tell("adsp: %u: play: the shared memory NOT MAPPED (answer %#x, %u bytes: %#x %#x)\n", step, gpr.opcode, gpr.length,
			    gpr.words[0], gpr.words[1]);
			goto fail;
		}
		playing.handle = gpr.words[0];
		tell("adsp: %u: play: the shared memory mapped on the APM: handle %#x\n", step, playing.handle);
	}
	if (!(playing.opened = graph_command(src_port, APM_CMD_GRAPH_OPEN, "open", adsp_spk_graph_open,
	    sizeof(adsp_spk_graph_open)))) {
		goto fail;
	}
	if (!graph_command(src_port, APM_CMD_SET_CFG, "calibration and tags", adsp_spk_graph_cfg, sizeof(adsp_spk_graph_cfg))) {
		/* (one parameter a module does not take fails the command; the rest are applied all the same) */
		tell("adsp: %u: play: going on regardless\n", step);
	}
	{
		/*
		 * the endpoint's PARAM_ID_MEDIA_FORMAT by APM_CMD_SET_CFG, before the prepare, as mainline's
		 * audioreach_shmem_set_media_format() sends it (the data command DATA_CMD_WR_SH_MEM_EP_MEDIA_FORMAT was
		 * answered only after the prepare, 2026-10-31): media_format {fixed point, PCM, 18 bytes} + {48000, 16 bits,
		 * LSB aligned, 16, q15, little endian, 2, FL FR}
		 */
		uint32_t mf[4 + 8] = { SPK_WR_EP_IID, PARAM_ID_MEDIA_FORMAT, 30, 0, 1, 0x09001000u, 18, 48000, 16u | 1u << 16,
			               16u | 15u << 16, 1u | 2u << 16, 1u | 2u << 8 };

		graph_command(src_port, APM_CMD_SET_CFG, "the endpoint's media format", mf, sizeof(mf));
	}
	{
		/*
		 * the PCM decoder's (0x40bf) and converter's (0x40c0) output: PARAM_ID_PCM_OUTPUT_FORMAT_CFG, as mainline's
		 * audioreach_pcm_set_media_format() sets it (not in Xiaomi's ACDB: Android's AGM sets it). Without it the
		 * container after them had no buffers when the first samples came: the DSP took an exception in its data
		 * handler, a NULL port buffer list (PC 0xb0126f8c, 2026-10-31). {fixed point, PCM, 18 bytes} + {16 bits, LSB
		 * aligned, 16, q15, little endian, deinterleaved unpacked (3), 0, 2 channels, FL FR}
		 */
		uint32_t of[2 * (4 + 8)];

		for (unsigned m = 0; m < 2; m++) {
			uint32_t *p = of + 12 * m;

			p[0] = m == 0 ? 0x40bfu : 0x40c0u;
			p[1] = 0x08001008u;
			p[2] = 30;
			p[3] = 0;
			p[4] = 1;
			p[5] = 0x09001000u;
			p[6] = 18;
			p[7] = 16u | 1u << 16;
			p[8] = 16u | 15u << 16;
			p[9] = 1u | 3u << 16;
			p[10] = 0u | 2u << 16;
			p[11] = 1u | 2u << 8;
		}
		graph_command(src_port, APM_CMD_SET_CFG, "the PCM decoder's and converter's output format", of, sizeof(of));
	}
	if (amp_gain != ~0u) {
		playing.amps = hakios_cs35l43_prepare(amp_gain);
		tell("adsp: %u: play: the amplifiers %s (gain %u dB)\n", step, playing.amps ? "SET UP" :
		    "NOT ALL SET UP: they stay off", amp_gain);
		if (!playing.amps) {
			hakios_cs35l43_quiesce();
		}
	}
	if (!graph_command(src_port, APM_CMD_GRAPH_PREPARE, "prepare", playing.list, playing.list_size) ||
	    !(playing.started = graph_command(src_port, APM_CMD_GRAPH_START, "start", playing.list, playing.list_size))) {
		goto fail;
	}
	playing.written0 = gpr.written;
	return true;
fail:
	play_down();
	return false;
}

/* how many of the periods sent the DSP has not given back yet */
static uint32_t
play_in_flight(void)
{
	return playing.sent - (gpr.written - playing.written0);
}

/* the next period to be filled (its samples), and then sent with play_send() */
static int16_t *
play_next(void)
{
	return (int16_t *)(playing.memory + 4096 * (playing.sent % PLAY_PERIODS));
}

static void
play_send(void)
{
	uint64_t address = PLAY_DSP_ADDRESS + 4096 * (playing.sent % PLAY_PERIODS);
	/* {address, handle, size, timestamp (none), flags 0, no metadata: address, handle, size} */
	uint32_t buffer[11] = { (uint32_t)address, (uint32_t)(address >> 32), playing.handle, PLAY_PERIOD_BYTES, 0, 0, 0, 0, 0, 0, 0 };

	gpr_ask(playing.src_port, SPK_WR_EP_IID, DATA_CMD_WR_SH_MEM_EP_DATA_BUFFER_V2, buffer, sizeof(buffer), 0);
	playing.sent++;
}

/* Everything of play_up()'s undone, the other way round (the amplifiers held in reset first). */
static void
play_down(void)
{
	uint32_t core = PRM_HW_CORE_LPASS;

	if (!playing.up) {
		return;
	}
	hakios_cs35l43_quiesce();
	if (playing.started) {
		graph_command(playing.src_port, APM_CMD_GRAPH_STOP, "stop", playing.list, playing.list_size);
	}
	if (playing.opened) {
		graph_command(playing.src_port, APM_CMD_GRAPH_CLOSE, "close", playing.list, playing.list_size);
	}
	if (playing.handle != 0) {
		gpr_ask(playing.src_port, GPR_APM_IID, APM_CMD_SHARED_MEM_UNMAP_REGIONS, &playing.handle, sizeof(playing.handle), 2000);
		tell("adsp: %u: play: the shared memory unmapped: answer %#x, %#x %#x\n", step, gpr.opcode, gpr.words[0], gpr.words[1]);
	}
	play_smmu_off();
	if (playing.clocked) {
		prm_command(PRM_CMD_RELEASE_HW_RSC, PARAM_ID_RSC_AUDIO_HW_CLK, (const uint32_t[2]){ 1, CLOCK_PRI_TDM_IBIT }, 2,
		    "the bit clock let go");
	}
	if (playing.core_voted) {
		prm_command(PRM_CMD_RELEASE_HW_RSC, PARAM_ID_RSC_HW_CORE, &core, 1, "the LPASS core let go");
	}
	for (unsigned i = 0; i < 4; i++) {
		wr(playing.tlmm + 0x1000UL * play_pins[i], playing.old_cfg[i]);
	}
	playing.up = false;
}

/* adsp_play=N: the test tone (see above) */
static void
graph_play(uint32_t src_port)
{
	uint32_t secs = 3, play = 1, gain = 10, below = 96;
	bool amps_on = false;
	uint64_t began;

	announce("play the speakers' graph: pins, PRM, SMMU, shared memory, open, calibration, start, a tone");
	PE_parse_boot_argn("adsp_play_secs", &secs, sizeof(secs));
	secs = MIN(MAX(secs, 1u), 10u);
	PE_parse_boot_argn("adsp_play", &play, sizeof(play));
	PE_parse_boot_argn("adsp_amp_gain", &gain, sizeof(gain));
	PE_parse_boot_argn("adsp_amp_below", &below, sizeof(below));
	/* adsp_play=2: the amplifiers too (hakios.cs35l43.c): audible */
	if (!play_up(src_port, play >= 2 ? gain : ~0u, true)) {
		return;
	}
	/* the tone: four periods in flight, another for each one done */
	began = now_us();
	while (now_us() - began < secs * 1000000ull) {
		while (play_in_flight() < 4) {
			play_send();
		}
		sleep_ms(2);
		if (playing.sent > 4 && gpr.written == playing.written0 && now_us() - began > 1000000) {
			break;          /* a second and nothing taken: no use going on */
		}
		if (playing.amps && !amps_on && gpr.written - playing.written0 >= 5) {
			/* the DSP takes samples, so the bit clock runs: the amplifiers on */
			amps_on = true;
			if (!hakios_cs35l43_start(-(int32_t)MIN(below, 800u))) {
				tell("adsp: %u: play: an amplifier DID NOT TAKE its start: both off\n", step);
				hakios_cs35l43_stop();
				playing.amps = false;
			}
		}
	}
	if (amps_on && playing.amps) {
		hakios_cs35l43_report("at the tone's end");
		hakios_cs35l43_stop();
	}
	{
		uint64_t ms = (now_us() - began) / 1000;
		uint32_t done = gpr.written - playing.written0;

		tell("adsp: %u: play: %u buffers of 20 ms sent, %u DONE (%u not ok, the last status %#x) in %llu ms: %s\n", step,
		    playing.sent, done, gpr.written_bad, gpr.written_status, ms, done == 0 ? "THE DSP TOOK NOTHING" :
		    done * 20 + 200 >= ms && done * 20 <= ms + 200 ? "THE DSP TAKES THE SAMPLES IN REAL TIME" :
		    "at a rate that is not 48 kHz");
	}
	play_down();
}

/*
 * ---- spk=1 (with adsp=1): what iOS plays, out of the speakers, until the run ends ----------------------------
 *
 * As hakios.sound.c's level 4 does it on the POCO X5 Pro: /dev/hakios-audio's writer (the audio server's real-time
 * thread, hakios.audio.c) puts frames into a ring and does not wait; a feeder thread of ours takes them from there
 * into each period of 20 ms the DSP is given (silence when there is nothing), four in flight, so the stream never
 * stops; on their way the samples go through the speakers' guard (hakios.guard.c: a high-pass filter, the power's
 * averages, a peak limiter), for want of the amplifiers' own protection firmware. The amplifiers are on only while
 * there is sound: started when a write is not silence, stopped after three seconds of silence; their level is
 * spk_below eighths of a dB under 0 (default 0, gain spk_gain, default 18 dB -- Android's --, boost bypassed) plus how far
 * under the loudest iOS's volume is, and off while iOS's volume is 0.
 */
#define SPK_RING_FRAMES         32768           /* 0.68 s; a power of two, the indices run on and wrap */
#define SPK_SILENCE             8               /* samples no larger than this are silence (as hakios.audio.c's) */
#define SPK_QUIET_BEFORE_OFF_US 3000000ull
/*
 * (2026-11-28, the crackling heard from the speakers) The feeder used to fill each period the moment the DSP gave one
 * back, with what the ring had at that moment and silence after it: whenever iOS's next write came a little after that
 * moment (its I/O cycles are not the DSP's 20 ms, and its thread wakes late under load), a hole of silence went into the
 * middle of the sound -- a click -- although the DSP still had 60 ms of sound queued. Now, while iOS's I/O runs, a
 * period goes out only full; one with less in it goes out only once the DSP has no more than SPK_LOW_IN_FLIGHT period
 * left (20 ms), and then its sound fades out over its last millisecond and the sound after the hole fades in. While
 * iOS's I/O does not run, the DSP is kept full of silence as before: four periods, the cushion the next sound starts on
 * (so iOS's writes may come up to 40 ms later than ever before without a hole; the latency is the old one, 80 ms).
 * Boot-arg spk_w=0: the old way. What happens is counted and said every two seconds while the amplifiers are on
 * ("adsp: spk: stats: ...", spk_stats()).
 */
#define SPK_ACTIVE_US           100000ull       /* a write this recent: iOS's I/O runs (it writes its silence too) */
#define SPK_LOW_IN_FLIGHT       1
#define SPK_FADE                48              /* frames: 1 ms */
#define SPK_STATS_US            2000000ull
#define SPK_BURST_US            2000ull         /* writes closer together than this are one of iOS's I/O cycles */
#define SPK_STRETCH_US          500000ull       /* no write for this long: the next one begins another stretch */

static int16_t spk_ring[SPK_RING_FRAMES * 2];
static volatile uint32_t spk_head, spk_tail;    /* frames: written by the sink, taken by the feeder */
static volatile uint64_t spk_last_sound_us, spk_last_write_us;
static volatile bool spk_stopping, spk_runs;
static uint64_t spk_ios_frames, spk_fed_frames;
static bool spk_hold = true;                    /* (spk_w=0: false) a period goes out only full while iOS writes */
static bool spk_fade_in;                        /* the next sound follows a hole */

/* what happened, for the stats: the writer's side (spk_sink; the feeder reads it, and resets the extremes) ... */
static struct {
	volatile uint64_t writes, bursts, late, lost, full_scale;       /* counts that only grow */
	volatile uint32_t burst_min, burst_max, peak;                   /* since the feeder's last look */
	volatile uint64_t gap_max_us;                                   /* the same: the longest time from one cycle to the next */
	uint64_t burst_us, burst_frames;                                /* the cycle being written: when it began, its frames */
	/* the stretch (writes with no pause of SPK_STRETCH_US): its first cycle's start, the frames of all its cycles but
	 * the latest, the latest one's start -- iOS's rate by the system's clock */
	volatile uint64_t stretch_us, stretch_frames, stretch_last_us;
} spk_in = { .burst_min = ~0u };
/* ... and the feeder's, while iOS's I/O runs */
static struct {
	uint64_t periods, holes_short, holes_empty, hole_frames, over6, over10, pause_max_us;
	uint32_t peak, flight_min, buffered_min, buffered_max;
} spk_out = { .flight_min = ~0u, .buffered_min = ~0u };

/* From the writer's thread, under hakios.audio.c's lock: never waits. */
static uint32_t
spk_sink(const int16_t *frames, uint32_t count)
{
	uint32_t head = spk_head, room = SPK_RING_FRAMES - (head - spk_tail), taken = count < room ? count : room, peak = 0;
	uint64_t now = now_us(), full = 0;
	bool sound = false;

	for (uint32_t i = 0; i < taken; i++) {
		int16_t left = frames[2 * i], right = frames[2 * i + 1];
		uint32_t l = (uint32_t)(left < 0 ? -(int32_t)left : left), r = (uint32_t)(right < 0 ? -(int32_t)right : right);

		spk_ring[2 * ((head + i) % SPK_RING_FRAMES)] = left;
		spk_ring[2 * ((head + i) % SPK_RING_FRAMES) + 1] = right;
		sound |= l > SPK_SILENCE || r > SPK_SILENCE;
		peak = MAX(peak, MAX(l, r));
		full += (l >= 32767) + (r >= 32767);
	}
	__asm__ volatile ("dmb ish" ::: "memory");
	spk_head = head + taken;
	spk_ios_frames += taken;
	spk_in.writes++;
	spk_in.lost += count - taken;
	spk_in.full_scale += full;
	if (peak > spk_in.peak) {
		spk_in.peak = peak;
	}
	/* one of iOS's I/O cycles: its frames come in writes close together (hakios.audio.c moves 1024 at a time) */
	if (spk_in.burst_us == 0 || now - spk_last_write_us > SPK_BURST_US) {
		uint64_t gap = now - spk_in.burst_us;

		if (spk_in.burst_us != 0 && gap < SPK_STRETCH_US) {
			/* the cycle before is complete; this one is late if it began more than 4 ms after the last one's frames ran out */
			spk_in.burst_min = MIN(spk_in.burst_min, (uint32_t)spk_in.burst_frames);
			spk_in.burst_max = MAX(spk_in.burst_max, (uint32_t)spk_in.burst_frames);
			if (gap > spk_in.gap_max_us) {
				spk_in.gap_max_us = gap;
			}
			spk_in.late += gap > spk_in.burst_frames * 1000000ull / HAKIOS_AUDIO_RATE + 4000;
			spk_in.stretch_frames += spk_in.burst_frames;
			spk_in.stretch_last_us = now;
		} else {
			spk_in.stretch_us = spk_in.stretch_last_us = now;
			spk_in.stretch_frames = 0;
		}
		spk_in.bursts++;
		spk_in.burst_us = now;
		spk_in.burst_frames = 0;
	}
	spk_in.burst_frames += count;
	spk_last_write_us = now;
	if (sound) {
		spk_last_sound_us = now;
	}
	return taken;
}

/*
 * A period from the ring, the rest of it silence; through the guard; out to memory. `active': iOS's I/O runs (what is
 * missing then is a hole, counted, and faded around); `flight': the periods the DSP still has.
 */
static void
spk_fill(int16_t *samples, bool active, uint32_t flight)
{
	uint32_t tail = spk_tail, available = spk_head - tail, n = MIN(available, 960u);
	bool hole = active && n < 960;

	__asm__ volatile ("dmb ish" ::: "memory");
	for (uint32_t i = 0; i < n; i++) {
		samples[2 * i] = spk_ring[2 * ((tail + i) % SPK_RING_FRAMES)];
		samples[2 * i + 1] = spk_ring[2 * ((tail + i) % SPK_RING_FRAMES) + 1];
	}
	bzero(samples + 2 * n, (960 - n) * 4);
	__asm__ volatile ("dmb ish" ::: "memory");
	spk_tail = tail + n;
	spk_fed_frames += n;
	if (spk_hold && n > 0 && spk_fade_in) {
		/* the sound after a hole: in over a millisecond */
		uint32_t fade = MIN(n, (uint32_t)SPK_FADE);

		for (uint32_t i = 0; i < fade; i++) {
			samples[2 * i] = (int16_t)((int32_t)samples[2 * i] * (int32_t)(i + 1) / (int32_t)(fade + 1));
			samples[2 * i + 1] = (int16_t)((int32_t)samples[2 * i + 1] * (int32_t)(i + 1) / (int32_t)(fade + 1));
		}
		spk_fade_in = false;
	}
	if (hole) {
		/* the sound before a hole: out over its last millisecond */
		uint32_t fade = MIN(n, (uint32_t)SPK_FADE);

		for (uint32_t i = 0; spk_hold && i < fade; i++) {
			uint32_t f = n - fade + i;

			samples[2 * f] = (int16_t)((int32_t)samples[2 * f] * (int32_t)(fade - i) / (int32_t)(fade + 1));
			samples[2 * f + 1] = (int16_t)((int32_t)samples[2 * f + 1] * (int32_t)(fade - i) / (int32_t)(fade + 1));
		}
		spk_fade_in = true;
		if (n == 0) {
			spk_out.holes_empty++;
		} else {
			spk_out.holes_short++;
		}
		spk_out.hole_frames += 960 - n;
	}
	hakios_guard_process(samples, 960);
	if (active) {
		/* what is buffered for the speakers once this period is out: the ring's rest, the DSP's periods and this one */
		uint32_t buffered = (available - n) + (flight + 1) * 960;

		spk_out.periods++;
		spk_out.flight_min = MIN(spk_out.flight_min, flight);
		spk_out.buffered_min = MIN(spk_out.buffered_min, buffered);
		spk_out.buffered_max = MAX(spk_out.buffered_max, buffered);
		for (uint32_t i = 0; i < 960; i++) {
			int32_t l = samples[2 * i], r = samples[2 * i + 1];
			uint32_t level = (uint32_t)MAX(l < 0 ? -l : l, r < 0 ? -r : r);

			spk_out.peak = MAX(spk_out.peak, level);
			spk_out.over6 += level > 16423;         /* 6 dB under full scale */
			spk_out.over10 += level > 10362;        /* 10 dB under */
		}
	}
	flush_dcache64((addr64_t)(vm_offset_t)samples, PLAY_PERIOD_BYTES, FALSE);
	settle();
}

/* tenths of a dB (hakios_guard_decibels()) as text: "-12.3", "-inf" */
static const char *
spk_db(char text[12], uint32_t peak)
{
	int tenths;

	if (peak == 0) {
		return "-inf";
	}
	tenths = hakios_guard_decibels((uint64_t)MIN(peak, 32768u) * MIN(peak, 32768u));       /* (the square: Q30 of full scale) */
	snprintf(text, 12, "%s%d.%d", tenths < 0 ? "-" : "", (tenths < 0 ? -tenths : tenths) / 10, (tenths < 0 ? -tenths : tenths) % 10);
	return text;
}

/* a rate in hundredths of a hertz: frames over microseconds */
static uint64_t
spk_rate(uint64_t frames, uint64_t us)
{
	return us == 0 ? 0 : frames * 100000000ull / us;
}

/*
 * Two lines of what happened since the last (when NULL: nothing said, only a new start for the next ones): iOS's side
 * (its rate by the system's clock over the window and over the whole stretch, its writes and I/O cycles, the longest time between two cycles, those late), the DSP's (its rate by
 * its "done" events, over the window and since the path came up), the feeder's (periods, holes, how low the DSP's
 * queue went, how much was buffered), the levels (from iOS, and after the guard: how many frames over 6 and 10 dB
 * under full scale -- with the boost bypassed the amplifiers' output runs out of battery voltage somewhere there at
 * 18 dB of gain), frames the ring had no room for, the DSP's "done" events that were not ok.
 */
static void
spk_stats(const char *when, uint64_t *last_us, uint64_t *last_frames, uint32_t *last_done, uint64_t *last_done_us,
    uint32_t done0, uint64_t done0_us)
{
	static uint64_t last_bursts, last_late, last_writes, last_lost, last_full;
	uint64_t now = now_us(), frames = spk_ios_frames, done_us = gpr.written_us, stretch_us, stretch_frames, stretch_last_us;
	uint64_t bursts = spk_in.bursts, late = spk_in.late, writes = spk_in.writes, lost = spk_in.lost, full = spk_in.full_scale;
	uint32_t done, burst_min = spk_in.burst_min, burst_max = spk_in.burst_max, peak_in = spk_in.peak;
	uint64_t gap = spk_in.gap_max_us, r_ios, r_stretch, r_dsp, r_dsp_all;
	struct hakios_guard_report guard;
	char t0[12], t1[12];

	__asm__ volatile ("dmb ish" ::: "memory");
	done = gpr.written;
	stretch_us = spk_in.stretch_us;
	stretch_frames = spk_in.stretch_frames;
	stretch_last_us = spk_in.stretch_last_us;
	spk_in.burst_min = ~0u;
	spk_in.burst_max = 0;
	spk_in.peak = 0;
	spk_in.gap_max_us = 0;
	hakios_guard_take_report(&guard);
	r_ios = spk_rate(frames - *last_frames, now - *last_us);
	r_stretch = spk_rate(stretch_frames, stretch_last_us - stretch_us);
	r_dsp = spk_rate((uint64_t)(done - *last_done) * 960, done_us - *last_done_us);
	r_dsp_all = spk_rate((uint64_t)(done - done0) * 960, done_us - done0_us);
	if (when != NULL) {
		/* (two lines: tell() keeps 400 characters of one) */
		tell("adsp: spk: stats%s: iOS %llu.%02llu Hz (%llu.%02llu over %llu s), %llu writes in %llu cycles of %u-%u frames, "
		    "longest gap %llu us, late %llu, lost %llu; DSP %llu.%02llu Hz (%llu.%02llu since up), not ok %u\n", when,
		    r_ios / 100, r_ios % 100, r_stretch / 100, r_stretch % 100, (stretch_last_us - stretch_us) / 1000000,
		    writes - last_writes, bursts - last_bursts, burst_min == ~0u ? 0 : burst_min, burst_max, gap, late - last_late,
		    lost - last_lost, r_dsp / 100, r_dsp % 100, r_dsp_all / 100, r_dsp_all % 100, gpr.written_bad);
		tell("adsp: spk: stats 2: periods %llu, short %llu, empty %llu (%llu ms of holes), DSP queue low %u, buffered %u-%u ms, "
		    "feeder pause %llu ms; peak in %s dBFS (full scale %llu), out %s dBFS, over -6 dBFS %llu, over -10 %llu, "
		    "guard limited %u\n", spk_out.periods, spk_out.holes_short, spk_out.holes_empty, spk_out.hole_frames / 48,
		    spk_out.flight_min == ~0u ? 0 : spk_out.flight_min, spk_out.buffered_min == ~0u ? 0 : spk_out.buffered_min / 48,
		    spk_out.buffered_max / 48, spk_out.pause_max_us / 1000, spk_db(t0, peak_in), full - last_full,
		    spk_db(t1, spk_out.peak), spk_out.over6, spk_out.over10, guard.limited_frames);
	}
	last_bursts = bursts;
	last_late = late;
	last_writes = writes;
	last_lost = lost;
	last_full = full;
	spk_out = (__typeof__(spk_out)){ .flight_min = ~0u, .buffered_min = ~0u };
	*last_us = now;
	*last_frames = frames;
	*last_done = done;
	*last_done_us = done_us;
}

/*
 * (2026-11-28) The amplifiers are set up, started, stopped and given the volume on a thread of their own: over I2C that
 * took the feeder 94 ms for a start and 322 ms for a start after a stop (set up again) -- longer than the DSP's 80 ms, so
 * the DSP ran dry at each start and what iOS wrote meanwhile stayed in the ring as latency for the rest of the sound.
 * The feeder asks (spk_amp_ask()), one thing at a time, and goes on feeding; it sees in `done' when it is done.
 */
enum { SPK_AMP_START = 1, SPK_AMP_STOP, SPK_AMP_VOLUME };
static struct {
	volatile uint32_t asked, done;          /* the feeder's requests, and how many of them the thread has done */
	volatile uint32_t what, gain;
	volatile int32_t volume;
	volatile bool prepare;                  /* (a start after a stop: the amplifiers were held in reset, set up again) */
	volatile bool ok, quit, runs;
	volatile uint64_t took_us;
} spk_amp;

static void
spk_amp_do(void)
{
	uint64_t began = now_us();

	switch (spk_amp.what) {
	case SPK_AMP_START:
		spk_amp.ok = (!spk_amp.prepare || hakios_cs35l43_prepare(spk_amp.gain)) && hakios_cs35l43_start(spk_amp.volume);
		if (!spk_amp.ok) {
			hakios_cs35l43_quiesce();
		}
		break;
	case SPK_AMP_STOP:
		hakios_cs35l43_stop();
		spk_amp.ok = true;
		break;
	default:
		hakios_cs35l43_volume(spk_amp.volume);
		spk_amp.ok = true;
		break;
	}
	spk_amp.took_us = now_us() - began;
}

static void
spk_amp_thread(__unused void *parameter, __unused wait_result_t result)
{
	while (!spk_amp.quit) {
		uint32_t asked = spk_amp.asked;

		if (asked != spk_amp.done) {
			__asm__ volatile ("dmb ish" ::: "memory");
			spk_amp_do();
			__asm__ volatile ("dmb ish" ::: "memory");
			spk_amp.done = asked;
		} else {
			sleep_ms(2);
		}
	}
	spk_amp.runs = false;
	thread_terminate(current_thread());
}

/* from the feeder, only when the last request is done */
static void
spk_amp_ask(uint32_t what, int32_t volume, bool prepare)
{
	spk_amp.what = what;
	spk_amp.volume = volume;
	spk_amp.prepare = prepare;
	__asm__ volatile ("dmb ish" ::: "memory");
	if (!spk_amp.runs) {
		/* (no thread: done here, the feeder waiting, as before) */
		spk_amp_do();
		spk_amp.done = spk_amp.asked + 1;
	}
	spk_amp.asked++;
}

static void
spk_thread(__unused void *parameter, __unused wait_result_t result)
{
	/* (gain 18, 0 dB: Android's amplifier gain, user asked for about twice as loud as 14 / -6 dB, 2026-10-31; the boost
	 * stays bypassed, which caps the power at what the battery's voltage drives) */
	uint32_t gain = 18, below = 0, generation = 0, extra = 0, starts = 0, hold = 1, last_done = 0, done0 = 0;
	uint64_t stats_us = 0, last_us = 0, last_frames = 0, last_done_us = 0, done0_us = 0;
	bool on = false, muted = false, given_up = false, busy = false, volume_due = false;
	thread_t amp_thread;

	PE_parse_boot_argn("spk_gain", &gain, sizeof(gain));
	PE_parse_boot_argn("spk_below", &below, sizeof(below));
	PE_parse_boot_argn("spk_w", &hold, sizeof(hold));
	spk_hold = hold != 0;
	gain = MIN(gain, 20u);
	/*
	 * (2026-12-11 vol1, owner: "too quiet on iOS") the guard's gain first, as board/sound.c has had it (sound_gain, 12 dB):
	 * Darwin's chain for the iPhone X's speaker (HakiosAudio: d22_speaker_general, its compressors and protection) keeps
	 * even a full-scale tone at the top volume 12.6 to 14.3 dB under full scale, and this path had 0 dB here. What goes
	 * over full scale is held by the guard's peak limiter, never clipped. spk_pregain=N eighths of a dB (default 96, most
	 * HAKIOS_GUARD_MAX_GAIN); with the amplifiers' boost on (cs35l43.c, spk_boost) the louder peaks are not clipped at
	 * the battery's voltage either.
	 */
	{
		uint32_t pregain = 96;

		PE_parse_boot_argn("spk_pregain", &pregain, sizeof(pregain));
		pregain = MIN(pregain, (uint32_t)HAKIOS_GUARD_MAX_GAIN);
		hakios_guard_configure(true, pregain);
		tell("adsp: spk: the guard's gain first: %u.%03u dB (spk_pregain)\n", pregain / 8, pregain % 8 * 125);
	}
	/*
	 * (2026-12-11 vol2) with libhakios-audiotune (root all301) iOS's chain no longer holds its top 12 dB down: the output
	 * sat at the guard's 3 dB peak ceiling the whole time (owner: "not louder"). The ceiling at full scale here (the
	 * limiter still holds every sample there; the power limits stay). spk_peak=N eighths of a dB under (default 0, most 24).
	 */
	{
		uint32_t peak = 0;

		PE_parse_boot_argn("spk_peak", &peak, sizeof(peak));
		hakios_guard_peak_limit(peak);
		tell("adsp: spk: peaks held %u.%03u dB under full scale (spk_peak)\n", MIN(peak, 24u) / 8, MIN(peak, 24u) % 8 * 125);
	}
	/* the guard reckons from Android's level: ours is at least 4 dB (gain 14, not 18) plus `below' under it */
	hakios_guard_attenuation(below + 8 * (18 - MIN(gain, 18u)));
	if (!play_up(3, gain, false)) {
		tell("adsp: spk: THE SPEAKERS' PATH DID NOT COME UP: iOS's sound goes nowhere\n");
		spk_runs = false;
		thread_terminate(current_thread());
	}
	spk_amp.gain = gain;
	spk_amp.quit = false;
	spk_amp.runs = true;
	if (kernel_thread_start(spk_amp_thread, NULL, &amp_thread) == KERN_SUCCESS) {
		thread_deallocate(amp_thread);
	} else {
		spk_amp.runs = false;   /* (spk_amp_ask() then does it itself, as before) */
	}
	hakios_audio_set_sink("the speakers (the audio DSP's speaker graph, hakios.adsp.c)", spk_sink);
	tell("adsp: spk: WHAT IOS PLAYS GOES TO THE SPEAKERS from here on (amplifiers at gain %u dB, %u.%03u dB under 0, "
	    "boost as cs35l43 says, through the guard; %s)\n", gain, below / 8, below % 8 * 125,
	    spk_hold ? "periods out only full while iOS writes, holes faded, stats every 2 s" : "spk_w=0: periods out at once, stats every 2 s");
	tell("adsp: spk: the amplifiers are started and stopped %s\n", spk_amp.runs ? "on a thread of their own (the feeder goes on)" :
	    "by the feeder (NO THREAD for them)");
	last_us = now_us();
	last_frames = spk_ios_frames;
	while (!spk_stopping) {
		uint64_t now = now_us(), sounded = spk_last_sound_us;
		uint32_t extra_now, generation_now;
		bool muted_now;

		while (play_in_flight() < 4) {
			uint32_t flight = play_in_flight();
			uint64_t wrote = spk_last_write_us;
			bool active = wrote != 0 && now_us() - wrote < SPK_ACTIVE_US;

			if (spk_hold && active && spk_head - spk_tail < 960 && flight > SPK_LOW_IN_FLIGHT) {
				break;          /* the DSP has enough for now: this period is filled once iOS's next cycle is in */
			}
			spk_fill(play_next(), active, flight);
			play_send();
		}
		if (done0_us == 0 && gpr.written_us != 0) {
			/* the DSP's first "done" since the path came up: its rate is reckoned from here */
			done0 = last_done = gpr.written;
			done0_us = last_done_us = gpr.written_us;
		}
		if (on && done0_us != 0 && now - stats_us >= SPK_STATS_US) {
			spk_stats("", &last_us, &last_frames, &last_done, &last_done_us, done0, done0_us);
			stats_us = now;
		}
		if (hakios_audio_volume(&extra_now, &muted_now, &generation_now) && generation_now != generation) {
			generation = generation_now;
			extra = extra_now;
			muted = muted_now;
			volume_due = true;
			tell("adsp: spk: iOS sets the volume: %s%u.%03u dB under the loudest\n", muted ? "muted, " : "", extra / 8,
			    extra % 8 * 125);
		}
		if (busy && spk_amp.done == spk_amp.asked) {
			/* the amplifiers' thread has done what it was asked */
			busy = false;
			if (spk_amp.what == SPK_AMP_START && !spk_amp.ok) {
				tell("adsp: spk: THE AMPLIFIERS DID NOT START; iOS's sound goes on to the DSP, unheard\n");
				given_up = true;
				on = false;
			} else if (spk_amp.what == SPK_AMP_START) {
				/* (the feeder went on meanwhile: the DSP's periods left say whether it ran out all the same) */
				tell("adsp: spk: iOS plays: the amplifiers are on (start %u; that took %llu ms, the DSP has %u periods left)\n",
				    starts, spk_amp.took_us / 1000, play_in_flight());
				/* the stats from here on */
				spk_stats(NULL, &last_us, &last_frames, &last_done, &last_done_us, done0, done0_us);
				stats_us = now_us();
			}
		}
		if (busy) {
			/* one thing at a time for the amplifiers */
		} else if (!on && !given_up && !muted && playing.amps && sounded != 0 && now - sounded < 100000) {
			/* (the amplifiers were held in reset when they last stopped: set up again, then on) */
			starts++;
			on = true;
			volume_due = false;
			spk_amp_ask(SPK_AMP_START, -(int32_t)MIN(below + extra, 800u), starts > 1);
			busy = true;
		} else if (on && (muted || now - sounded > SPK_QUIET_BEFORE_OFF_US)) {
			if (!muted && done0_us != 0) {
				spk_stats(" (the last before the amplifiers go off)", &last_us, &last_frames, &last_done, &last_done_us,
				    done0, done0_us);
			}
			spk_amp_ask(SPK_AMP_STOP, 0, false);
			busy = true;
			on = false;
			tell("adsp: spk: %s: the amplifiers are off\n", muted ? "muted" : "three seconds of silence");
		} else if (on && volume_due) {
			volume_due = false;
			spk_amp_ask(SPK_AMP_VOLUME, -(int32_t)MIN(below + extra, 800u), false);
			busy = true;
		}
		sleep_ms(2);
		{
			/* how long the feeder stood still between two looks (2 ms asked): over 60 ms the DSP runs out */
			uint64_t pause = now_us() - now;

			spk_out.pause_max_us = MAX(spk_out.pause_max_us, pause);
		}
	}
	hakios_audio_set_sink("nothing", NULL);
	/* the amplifiers' thread: what it was asked finished, then off with it (and the amplifiers, from here) */
	for (unsigned ms = 0; ms < 2000 && spk_amp.done != spk_amp.asked; ms++) {
		sleep_ms(1);
	}
	spk_amp.quit = true;
	for (unsigned ms = 0; ms < 2000 && spk_amp.runs; ms++) {
		sleep_ms(1);
	}
	if (on) {
		hakios_cs35l43_stop();
	}
	tell("adsp: spk: the speakers' path stops: from iOS %llu frames came, %llu went to the DSP; %u periods sent, %u done; "
	    "the amplifiers started %u times\n", spk_ios_frames, spk_fed_frames, playing.sent, gpr.written - playing.written0,
	    starts);
	play_down();
	spk_runs = false;
	thread_terminate(current_thread());
}

static void
spk_start(void)
{
	thread_t thread;
	uint32_t on = 0;

	if (!PE_parse_boot_argn("spk", &on, sizeof(on)) || on == 0) {
		return;
	}
	spk_stopping = false;
	spk_runs = true;
	if (kernel_thread_start(spk_thread, NULL, &thread) != KERN_SUCCESS) {
		spk_runs = false;
		tell("adsp: spk: no thread\n");
		return;
	}
	thread_deallocate(thread);
}

/* before the DSP is shut down: the feeder stopped and everything of the speakers' put back */
static void
spk_stop(void)
{
	spk_stopping = true;
	for (unsigned ms = 0; ms < 5000 && spk_runs; ms++) {
		sleep_ms(1);
	}
}

/*
 * ---- adsp_mic=1: the microphones' blocks looked at (read only), as hakios.mic.c's mic=1 does on the POCO X5 Pro ----
 *
 * On popsicle (Android's live tree: lpass-cdc, version 7) the analog microphones are on the WCD939x codec, whose TX
 * side (wcd939x-tx-slave, SoundWire ID 0x000e01170223) is on the VA macro's SoundWire master (va_swr_master, at
 * 0x7630000; master ID 3); its samples go into the TX macro's decimators (tx-macro at 0x6AE0000; "bot-main-amic":
 * TX DEC2 from SWR_MIC2, ADC2 from AMIC1) and out through CODEC_DMA-LPAIF_RXTX-TX-3. The LPASS's clocks are the DSP's
 * to give, asked of the PRM as the tree's audio-ref-clk nodes have them: the LPASS core and audio hardware votes
 * (PARAM_ID_RSC_HW_CORE 1 and 2: q6prm's LPASS_HW_MACRO_VOTE, LPASS_HW_DCODEC_VOTE), tx_core_clk (0x30c) and
 * va_core_clk (0x307) at 19.2 MHz. Without them the blocks are not to be touched at all (an access may hang the bus):
 * only when all four are given are the registers read -- the macros' clock controls, the master's version and status,
 * the master's LPI pins (0, 1, 2, 14: swr_tx_*_active, function 1) and the codec's reset (GPIO 161) -- and nothing is
 * written to any of them; then the clocks and votes are given back.
 */
#define MIC_TX_MACRO_PHYS       0x06ae0000UL
#define MIC_VA_MACRO_PHYS       0x07660000UL
#define MIC_SWR_PHYS            0x07630000UL
#define MIC_LPI_PHYS            0x07760000UL
#define CLOCK_TX_CORE_MCLK      0x30cu
#define CLOCK_VA_CORE_MCLK      0x307u
#define CODEC_MCLK              19200000u

static void
mic_look(void)
{
	static const struct { const char *name; uint32_t offset; } tx[] = {
		{ "MCLK_CONTROL", 0x000 }, { "FS_CNT_CONTROL", 0x004 }, { "SWR_CONTROL", 0x008 }, { "TOP_CFG0", 0x080 },
		{ "SWR_CTRL", 0x088 }, { "FREQ_MCLK", 0x090 }, { "SWR_AMIC0_CTL", 0x0d0 }, { "SWR_AMIC1_CTL", 0x0d4 },
	}, va[] = {
		{ "MCLK_CONTROL", 0x000 }, { "FS_CNT_CONTROL", 0x004 }, { "SWR_CONTROL", 0x008 }, { "TOP_CFG0", 0x080 },
	}, swr[] = {
		{ "COMP_HW_VERSION", 0x000 }, { "COMP_CFG", 0x004 }, { "COMP_STATUS", 0x014 }, { "COMP_PARAMS", 0x100 },
		{ "COMP_MASTER_ID", 0x104 }, { "INTERRUPT_STATUS", 0x200 }, { "ENUMERATOR_CFG", 0x500 },
		{ "ENUMERATOR_STATUS", 0x504 },
	};
	static const unsigned lpi_pins[] = { 0, 1, 2, 14 };
	uint32_t core = PRM_HW_CORE_LPASS, dcodec = 2;
	bool voted[2], clocked[2];

	announce("look at the microphones' blocks: the LPASS votes and the TX/VA clocks from the PRM, then their registers, "
	    "read only");
	voted[0] = prm_command(PRM_CMD_REQUEST_HW_RSC, PARAM_ID_RSC_HW_CORE, &core, 1, "mic: the LPASS core voted for");
	voted[1] = prm_command(PRM_CMD_REQUEST_HW_RSC, PARAM_ID_RSC_HW_CORE, &dcodec, 1, "mic: the LPASS audio (dcodec) voted for");
	{
		uint32_t tx_clock[5] = { 1, CLOCK_TX_CORE_MCLK, CODEC_MCLK, 1, 0 }, va_clock[5] = { 1, CLOCK_VA_CORE_MCLK, CODEC_MCLK, 1, 0 };

		clocked[0] = prm_command(PRM_CMD_REQUEST_HW_RSC, PARAM_ID_RSC_AUDIO_HW_CLK, tx_clock, 5, "mic: tx_core_clk at 19.2 MHz");
		clocked[1] = prm_command(PRM_CMD_REQUEST_HW_RSC, PARAM_ID_RSC_AUDIO_HW_CLK, va_clock, 5, "mic: va_core_clk at 19.2 MHz");
	}
	if (voted[0] && voted[1] && clocked[0] && clocked[1]) {
		vm_offset_t txm = ml_io_map(MIC_TX_MACRO_PHYS, 0x1000), vam = ml_io_map(MIC_VA_MACRO_PHYS, 0x1000);
		/* (the codec's reset pin's page alone: a second 1 MB mapping of the TLMM left none for the speakers' play_up(),
		 * "kmem_alloc(..., 1048576, ...): failed with 3" under io_map, 2026-11-01) */
		vm_offset_t lpi = ml_io_map(MIC_LPI_PHYS, 0x10000), tlmm = ml_io_map(PLAY_TLMM_PHYS + 0x1000UL * 161, 0x1000) - 0x1000UL * 161;
		char line[400];
		int at = 0;

		for (size_t i = 0; i < sizeof(tx) / sizeof(tx[0]); i++) {
			at += snprintf(line + at, sizeof(line) - (size_t)at, " %s=%x", tx[i].name, rd(txm + tx[i].offset));
		}
		tell("adsp: mic: TX macro:%s\n", line);
		at = 0;
		for (size_t i = 0; i < sizeof(va) / sizeof(va[0]); i++) {
			at += snprintf(line + at, sizeof(line) - (size_t)at, " %s=%x", va[i].name, rd(vam + va[i].offset));
		}
		tell("adsp: mic: VA macro:%s\n", line);
		at = 0;
		for (size_t i = 0; i < sizeof(lpi_pins) / sizeof(lpi_pins[0]); i++) {
			at += snprintf(line + at, sizeof(line) - (size_t)at, " gpio%u=%x/%x", lpi_pins[i], rd(lpi + 0x1000UL * lpi_pins[i]),
			    rd(lpi + 0x1000UL * lpi_pins[i] + 4));
		}
		tell("adsp: mic: LPI pins (SoundWire TX: config/in-out):%s; the codec's reset GPIO 161: %x/%x\n", line,
		    rd(tlmm + 0x1000UL * 161), rd(tlmm + 0x1000UL * 161 + 4));
		/* (last: a block of its own, not yet known) */
		{
			vm_offset_t m = ml_io_map(MIC_SWR_PHYS, 0x2000);

			at = 0;
			for (size_t i = 0; i < sizeof(swr) / sizeof(swr[0]); i++) {
				at += snprintf(line + at, sizeof(line) - (size_t)at, " %s=%x", swr[i].name, rd(m + swr[i].offset));
			}
			tell("adsp: mic: the TX SoundWire master:%s\n", line);
		}
	} else {
		tell("adsp: mic: NOT ALL GIVEN (votes %d %d, clocks %d %d): the blocks are not touched\n", voted[0], voted[1],
		    clocked[0], clocked[1]);
	}
	if (clocked[1]) {
		prm_command(PRM_CMD_RELEASE_HW_RSC, PARAM_ID_RSC_AUDIO_HW_CLK, (const uint32_t[2]){ 1, CLOCK_VA_CORE_MCLK }, 2,
		    "mic: va_core_clk let go");
	}
	if (clocked[0]) {
		prm_command(PRM_CMD_RELEASE_HW_RSC, PARAM_ID_RSC_AUDIO_HW_CLK, (const uint32_t[2]){ 1, CLOCK_TX_CORE_MCLK }, 2,
		    "mic: tx_core_clk let go");
	}
	if (voted[1]) {
		prm_command(PRM_CMD_RELEASE_HW_RSC, PARAM_ID_RSC_HW_CORE, &dcodec, 1, "mic: the dcodec vote let go");
	}
	if (voted[0]) {
		prm_command(PRM_CMD_RELEASE_HW_RSC, PARAM_ID_RSC_HW_CORE, &core, 1, "mic: the core vote let go");
	}
}

/*
 * ---- adsp_rec=1: the handset mic's record graph, run for adsp_rec_secs (default 3, at most 10) ----------------------
 *
 * Its graph is what GSL opens for the key vector DEVICETX handset mic, INSTANCE 1, STREAMTX PCM record (Xiaomi's ACDB:
 * hakios.adsp_graph_rec.h, by acdbopen.py with HAKIOS_GRAPH=rec): the device subgraph 0xb0000003 (the codec DMA
 * source 0x43ad, CODEC_DMA-LPAIF_RXTX-TX-3), the processing one 0xb00000d3, the stream's 0xb000010f, which ends in
 * the read shared memory endpoint (0x46f7) behind the PCM converter (0x46f4) and encoder (0x46f5). As the speakers'
 * test, with the votes and clocks mic_look() asks for: our 64 KB through the SMMU (play_smmu_on: the speakers' path is
 * not up yet) and on the APM, the graph opened, calibrated (its data logging modules off, as the speakers'), the PCM
 * output set to 48 kHz, 16 bits, one channel, interleaved, prepared and started; then 20 ms buffers asked of the read
 * endpoint (DATA_CMD_RD_SH_MEM_EP_DATA_BUFFER_V2), four in flight, and what comes back said: how many, their sizes,
 * and the samples' peak and average level. The codec, the TX macro and the SoundWire bus are not set up by this: with
 * them idle no buffer may come back at all, or only silence -- which says the DSP's side works.
 */
#include "sm8850_adsp_graph_rec.h"

#define DATA_CMD_RD_SH_MEM_EP_DATA_BUFFER_V2    0x0400100Bu
#define PARAM_ID_MODULE_ENABLE                  0x08001026u
#define PARAM_ID_PCM_OUTPUT_FORMAT_CFG          0x08001008u
/*
 * ---- adsp_mic_ios=N: the microphone for iOS (2026-11-12, patch-mic-ios.py) ---------------------------------------
 *
 * /dev/hakios-mic as hakios.mic.c makes it on the POCO X5 Pro (HakiosAudio.driver's device "Codec" reads it: 16-bit
 * samples, one channel, 48 kHz; a read never waits and keeps the reader about 40 ms behind), fed by rec_try() below.
 * 1: the record graph starts at iOS's first open and runs until the run ends; 2: up and down with each open / close.
 */
#define REC_RING_FRAMES         16384           /* 341 ms; a power of two */
#define REC_RING_KEEP           1920            /* 40 ms: how far behind the DSP a reader is kept */
#define REC_RING_MOST           4800            /* 100 ms: more than this waiting, and the oldest is skipped */

static bool rec_ios;                            /* rec_try() runs for iOS (the thread below), not as the adsp_rec test */
static uint32_t rec_ios_mode;
static volatile bool rec_ios_stopping, rec_ios_runs;
static volatile uint32_t rec_ios_wants;         /* the device is open */
/* (12-09 ims11) CALL AUDIO: mpss's wish, the voice thread busy, the mic thread inside rec_try, rec_try in voice mode */
static volatile bool voice_wanted, voice_active, rec_in_try;
static volatile bool voice_speaker;     /* (2026-12-11 sip9) iOS's speaker button: the top amplifier on the loudspeaker */
static bool rec_voice;
static void voice_graphs(uint32_t src_port);
static uint64_t rec_dsp_base;                   /* where the DSP sees the recorder's memory */
static bool rec_own_smmu;                       /* the recorder set the SMMU up itself (no speakers' mapping to join) */
static int16_t *rec_ring;
static volatile uint64_t rec_ring_written;
static uint64_t rec_ring_read, rec_ring_skipped, rec_ring_dry;
static bool rec_ring_primed;

static bool
rec_ios_goes(void)
{
	return !rec_ios_stopping && !voice_wanted && (rec_ios_mode != 2 || rec_ios_wants);
}

/* channel 0 of a period of two channels (960 frames) into the ring */
static void
rec_ring_put(const int16_t *stereo)
{
	uint64_t at = rec_ring_written;

	if (rec_ring == NULL) {
		return;
	}
	for (uint32_t i = 0; i < 960; i++) {
		rec_ring[(at + i) % REC_RING_FRAMES] = stereo[2 * i];
	}
	__atomic_store_n(&rec_ring_written, at + 960, __ATOMIC_RELEASE);
}

static int
rec_dev_read(__unused dev_t dev, struct uio *uio, __unused int ioflag)
{
	uint64_t written = __atomic_load_n(&rec_ring_written, __ATOMIC_ACQUIRE), avail, want;
	int error = 0;

	if (rec_ring == NULL || uio_resid(uio) < 2) {
		return 0;
	}
	want = (uint64_t)uio_resid(uio) / 2;
	avail = written - rec_ring_read;
	if (avail > REC_RING_MOST) {
		rec_ring_skipped += avail - REC_RING_KEEP;
		rec_ring_read = written - REC_RING_KEEP;
		avail = REC_RING_KEEP;
	}
	if (!rec_ring_primed) {
		if (avail < REC_RING_KEEP) {
			return 0;
		}
		rec_ring_primed = true;
	}
	if (avail < want) {
		rec_ring_dry++;
		rec_ring_primed = false;
	}
	while (want > 0 && avail > 0 && error == 0) {
		uint64_t at = rec_ring_read % REC_RING_FRAMES, n = want < avail ? want : avail;

		n = n < REC_RING_FRAMES - at ? n : REC_RING_FRAMES - at;
		error = uiomove((caddr_t)&rec_ring[at], (int)(n * 2), uio);
		rec_ring_read += n;
		want -= n;
		avail -= n;
	}
	return error;
}

static int
rec_dev_open(__unused dev_t dev, __unused int flags, __unused int type, __unused struct proc *p)
{
	rec_ring_primed = false;
	rec_ring_read = __atomic_load_n(&rec_ring_written, __ATOMIC_ACQUIRE);
	rec_ios_wants = 1;
	return 0;
}

static int
rec_dev_close(__unused dev_t dev, __unused int flags, __unused int type, __unused struct proc *p)
{
	rec_ios_wants = 0;
	return 0;
}

static const struct cdevsw rec_cdevsw = {
	.d_open = rec_dev_open, .d_close = rec_dev_close, .d_read = rec_dev_read, .d_write = eno_rdwrt,
	.d_ioctl = eno_ioctl, .d_stop = eno_stop, .d_reset = eno_reset, .d_select = eno_select,
	.d_mmap = eno_mmap, .d_strategy = eno_strat, .d_type = 0
};

/* 64 KB more behind PLAY_IOVA + off, in the level-3 table the speakers' mapping is made of (entries not valid before) */
static bool
play_smmu_add(vm_offset_t memory, uint32_t off)
{
	if (play_l3 == NULL || play_group == ~0u || off + PLAY_BYTES > 0x200000) {
		return false;
	}
	for (uint32_t o = 0; o < PLAY_BYTES; o += 0x1000) {
		play_l3[((PLAY_IOVA + off + o) >> 12) & 0x1ff] = kvtophys(memory + o) | 3 | 1u << 6 | 3u << 8 | 1u << 10;
	}
	flush_dcache64((addr64_t)(vm_offset_t)play_l3, 4096, FALSE);
	settle();
	return true;
}

#define REC_RD_EP_IID                           0x46f7u
#define REC_PERIOD_BYTES                        3840u   /* 20 ms of one 16-bit channel at 48 kHz */
#define REC_PARTS       (sizeof(adsp_rec_graph_parts) / sizeof(adsp_rec_graph_parts[0]))

/*
 * MODULE_ID_DATA_LOGGING instances. 2026-11-09: the graph is now the HANDSET mic's (DEVICETX 0xa3000004 + DEVICEPP_TX 0xad000002
 * Fluence SMECNS, as Xiaomi's usecaseKvManager.xml for PAL_DEVICE_IN_HANDSET_MIC deep-buffer records; the 11-02/03 runs used
 * 0xa3000001 = Speaker_Mic by mistake: device subgraph 0xb0000003, endpoint 0x43ad). Old graph: ~/port/work/hakios.adsp_graph_rec.h.speaker-mic.
 */
/* 21:35: the Fluence SMECNS one (0xad000002) was REFUSED at GRAPH_OPEN (status 1; kept: ~/port/work/hakios.adsp_graph_rec.h.handset-fluence):
 * now DEVICETX 0xa3000004 without a DEVICEPP_TX key: subgraphs 0xb000010f / 0xb00000d1 / 0xb0000039 */
static const uint32_t rec_logging[] = { 0x46f6, 0x46f8, 0x4147 };       /* (those of the Android recorder graph, 2026-11-10) */

/*
 * ---- adsp_mic_hw=N (with adsp_rec=1): the microphone's hardware, brought up in stages, each one read back ----------
 *
 * From Linux 7.0 (reference only, ~/port/ref/linux-audio): lpass-va-macro.c / lpass-tx-macro.c (clock and SWR gates),
 * drivers/soundwire/qcom.c (the master's init, version 2.x layout), pinctrl-lpass-lpi.c (the LPI pins).
 *   1: VA and TX macros: MCLK, FS counter, the VA macro's SoundWire clock gate (reset pulse); registers read back.
 *   2: the codec's reset (GPIO 161) released, the SoundWire pins (LPI 0 1 2 14) to function 1, the master initialised
 *      (qcom_swrm_init), then its enumerator and slave status read: does the WCD939x TX slave (0x000e01170223) show up?
 * Nothing is written before the PRM has given the LPASS votes and the TX/VA clocks (see mic_look()).
 */
#include "sm8850_adsp_mic_cal.h"

#define MIC_SWR_ENUM_CFG        0x500
#define MIC_SWR_FRAME_CTRL0     0x101c
#define MIC_SWR_MCP_CFG         0x1048
#define MIC_SWR_SLV_STATUS      0x1090
#define MIC_SWR_LINK_EE         0x018
#define MIC_SWR_CMD_FIFO_CFG    0x314
#define MIC_SWR_V2_CLK_CTRL     0x5060
#define MIC_SWR_V2_LINK_STATUS  0x5064
#define MIC_SWR_V2_IRQ_STATUS   0x5000
#define MIC_SWR_V2_IRQ_CLEAR    0x5008
#define MIC_SWR_V2_CMD_STATUS   0x5050

static void
mic_upd(vm_offset_t address, uint32_t mask, uint32_t value)
{
	wr(address, (rd(address) & ~mask) | (value & mask));
}

/*
 * The master's command FIFO (qcom_swrm_cmd_fifo_wr_cmd / _rd_cmd, v2 layout): a command word is
 * reg | id << 16 | dev << 20 | data << 24 (a read's data = its length, 1); the read's answer comes back in the read FIFO,
 * the byte in [7:0] and the command id in [11:8].
 */
static vm_offset_t mic_swr_base;
static vm_offset_t mic_tx_base, mic_va_base;   /* (2026-11-11) mic_hw's macro mappings, for rec_try's sequence */
#include "sm8850_adsp_mic_seq.h"               /* HyperOS's writes around its recording START (gen-seq.py) */
static uint32_t mic_swr_wid, mic_swr_rid, mic_swr_depth = 8;

static uint32_t
mic_swr_next(uint32_t *id)
{
	*id = *id < 14 ? *id + 1 : 0;
	return *id;
}

static bool
mic_swr_wait_wr(void)
{
	for (unsigned i = 0; i < 40; i++) {
		if (((rd(mic_swr_base + MIC_SWR_V2_CMD_STATUS) >> 8) & 0x1f) < mic_swr_depth) {
			return true;
		}
		sleep_us(500);
	}
	return false;
}

static bool
mic_swr_write(uint32_t dev, uint32_t reg, uint32_t value)
{
	if (!mic_swr_wait_wr()) {
		return false;
	}
	wr(mic_swr_base + 0x5020, (reg & 0xffff) | mic_swr_next(&mic_swr_wid) << 16 | dev << 20 | (value & 0xff) << 24);
	return true;
}

static bool
mic_swr_read(uint32_t dev, uint32_t reg, uint32_t *value)
{
	uint32_t id = mic_swr_next(&mic_swr_rid), word = 0;

	for (unsigned attempt = 0; attempt < 3; attempt++) {
		(void)mic_swr_wait_wr();
		sleep_us(100);
		wr(mic_swr_base + 0x5024, (reg & 0xffff) | id << 16 | dev << 20 | 1u << 24);
		sleep_us(250);
		for (unsigned i = 0; i < 31 && ((rd(mic_swr_base + MIC_SWR_V2_CMD_STATUS) >> 16) & 0x1f) == 0; i++) {
			sleep_us(500);
		}
		if (((rd(mic_swr_base + MIC_SWR_V2_CMD_STATUS) >> 16) & 0x1f) != 0) {
			word = rd(mic_swr_base + 0x5040);
			if (((word >> 8) & 0xf) == id) {
				*value = word & 0xff;
				return true;
			}
		}
		wr(mic_swr_base + 0x308, 1);            /* flush the FIFOs and try again */
		sleep_us(500);
	}
	*value = word & 0xff;
	return false;
}

static void
mic_hw(uint32_t level)
{
	static vm_offset_t va, tx, lpi, tlmm, swr;
	static const unsigned lpi_pins[] = { 0, 1, 2, 14 };

	if (level == 0) {
		return;
	}
	if (va == 0) {
		va = ml_io_map(MIC_VA_MACRO_PHYS, 0x1000);
		tx = ml_io_map(MIC_TX_MACRO_PHYS, 0x1000);
		mic_va_base = va;
		mic_tx_base = tx;
	}
	/* stage 1 */
	mic_upd(va + 0xd0, 0xee, 0xcc);         /* SWR_MIC_CTL0..2: clock divider 1 */
	mic_upd(va + 0xd4, 0xee, 0xcc);
	mic_upd(va + 0xd8, 0xee, 0xcc);
	mic_upd(va + 0x000, 1, 1);              /* MCLK_CONTROL: enable */
	mic_upd(va + 0x004, 1, 1);              /* FS_CNT_CONTROL: enable */
	mic_upd(va + 0x008, 2, 2);              /* SWR_CONTROL: reset */
	mic_upd(va + 0x008, 1, 1);              /* SWR clock on */
	sleep_ms(1);
	mic_upd(va + 0x008, 2, 0);              /* reset released */
	mic_upd(tx + 0x090, 1, 0);              /* FREQ_MCLK: not 9.6 MHz (our MCLK is 19.2) */
	mic_upd(tx + 0x000, 1, 1);
	mic_upd(tx + 0x004, 1, 1);
	settle();
	tell("adsp: mic_hw 1: VA macro MCLK %x FS_CNT %x SWR_CONTROL %x MIC_CTL %x %x %x; TX macro MCLK %x FS_CNT %x FREQ %x\n",
	    rd(va + 0x000), rd(va + 0x004), rd(va + 0x008), rd(va + 0xd0), rd(va + 0xd4), rd(va + 0xd8), rd(tx + 0x000),
	    rd(tx + 0x004), rd(tx + 0x090));
	if (level < 2) {
		return;
	}
	/* stage 2 */
	if (lpi == 0) {
		lpi = ml_io_map(MIC_LPI_PHYS, 0x10000);
		tlmm = ml_io_map(PLAY_TLMM_PHYS + 0x1000UL * 161, 0x1000) - 0x1000UL * 161;
		swr = ml_io_map(MIC_SWR_PHYS, 0x8000);
	}
	/* the codec in reset first (output low), then the pins, then the reset released */
	wr(tlmm + 0x1000UL * 161 + 4, 0);
	wr(tlmm + 0x1000UL * 161, 1u << 9 | 3u << 6);            /* GPIO function 0, output, 8 mA */
	sleep_ms(5);
	for (unsigned i = 0; i < 4; i++) {
		wr(lpi + 0x1000UL * lpi_pins[i], 1u << 2 | 3u << 6);   /* function 1 (SWR TX), 8 mA... */
	}
	tell("adsp: mic_hw 2: LPI pins now %x %x %x %x\n", rd(lpi), rd(lpi + 0x1000), rd(lpi + 0x2000), rd(lpi + 0xe000));
	wr(tlmm + 0x1000UL * 161 + 4, 2);                        /* reset released: the codec runs */
	sleep_ms(20);
	/*
	 * (12-10 ims12) brought up AGAIN (a second call, another recording): the master reset first, as Linux's
	 * swrm_runtime_resume -- the codec was just reset (its enumeration gone) and calls 2/3 of 12-10 then had every codec
	 * read ignored (irq bit 19, CMD_IGNORED_AND_EXEC_CONTINUED). Boot-arg mic_swr_reset=0: not.
	 */
	{
		static bool swr_before;
		uint32_t reset = 1;

		PE_parse_boot_argn("mic_swr_reset", &reset, sizeof(reset));
		if (swr_before && reset) {
			wr(swr + 0x008, 1);                              /* SWRM_COMP_SW_RESET */
			sleep_us(200);
			mic_swr_rid = mic_swr_wid = 0;
			tell("adsp: mic_hw 2: the SoundWire master reset (it ran before: irq was %x)\n", rd(swr + MIC_SWR_V2_IRQ_STATUS));
		}
		swr_before = true;
	}
	/* the master, as qcom_swrm_init() for version 2.x */
	mic_upd(swr + MIC_SWR_FRAME_CTRL0, 0xff, 1u << 3 | 7u);   /* 50 rows (index 1), 16 columns (index 7) */
	wr(swr + MIC_SWR_ENUM_CFG, 1);                           /* auto enumeration */
	mic_upd(swr + MIC_SWR_MCP_CFG, 0x1f << 17, 0x1fu << 17); /* no pings */
	wr(swr + MIC_SWR_LINK_EE, 1);
	wr(swr + MIC_SWR_V2_CLK_CTRL, 1);
	wr(swr + MIC_SWR_CMD_FIFO_CFG, 7u | 1u << 31);
	wr(swr + 0x004, 1);                                      /* COMP_CFG: enable */
	wr(swr + 0x004, 2);
	wr(swr + MIC_SWR_V2_IRQ_CLEAR, 0xffffffffu);
	wr(swr + 0x004, 3);
	for (unsigned i = 0; i < 100 && !(rd(swr + MIC_SWR_V2_LINK_STATUS) & 1); i++) {
		sleep_us(500);
	}
	sleep_ms(50);
	tell("adsp: mic_hw 2: SWR master: link status %x (frame gen on = 1), slave status %x, enumerator cfg %x, irq %x, params %x, "
	    "slave 1 id %x %x, slave 2 id %x %x\n", rd(swr + MIC_SWR_V2_LINK_STATUS), rd(swr + MIC_SWR_SLV_STATUS),
	    rd(swr + MIC_SWR_ENUM_CFG), rd(swr + MIC_SWR_V2_IRQ_STATUS), rd(swr + 0x100), rd(swr + 0x530 + 8), rd(swr + 0x534 + 8),
	    rd(swr + 0x530 + 16), rd(swr + 0x534 + 16));
	if (level < 3) {
		return;
	}
	/* stage 3: the codec's registers over the bus (slave device number 1) */
	mic_swr_base = swr;
	mic_swr_depth = (rd(swr + 0x100) >> 10) & 0x1f;
	{
		static const struct { uint32_t reg; const char *name; } regs[] = {
			{ 0x3401, "CHIP_ID0" }, { 0x3402, "CHIP_ID1" }, { 0x3403, "CHIP_ID2" }, { 0x3404, "CHIP_ID3" },
			{ 0x3406, "CDC_RST_CTL" }, { 0x3408, "CDC_ANA_CLK_CTL" }, { 0x3409, "CDC_DIG_CLK_CTL" }, { 0x3001, "ANA_BIAS" },
			{ 0x3022, "ANA_MICB1" }, { 0x3023, "ANA_MICB2" }, { 0x3025, "ANA_MICB3" }, { 0x300f, "ANA_TX_CH2" },
		};
		char line[400];
		int at = 0;
		uint32_t v;

		for (size_t i = 0; i < sizeof(regs) / sizeof(regs[0]); i++) {
			bool ok = mic_swr_read(1, regs[i].reg, &v);

			at += snprintf(line + at, sizeof(line) - (size_t)at, " %s=%x%s", regs[i].name, v, ok ? "" : "(NO ANSWER)");
		}
		tell("adsp: mic_hw 3: WCD939x over SoundWire (FIFO depth %u):%s; bus irq %x cmd status %x\n", mic_swr_depth, line,
		    rd(swr + MIC_SWR_V2_IRQ_STATUS), rd(swr + MIC_SWR_V2_CMD_STATUS));
	}
	if (level < 4) {
		return;
	}
	/*
	 * stage 4: the whole path as HyperOS has it while a voice note records (snapshots taken read only on 2026-11-02:
	 * the codec's and the TX macro's regmaps, the master's and the slave's data port registers; mkmiccal.py). Replayed in
	 * the order: codec clocks, codec analog block, master data ports 2 and 3, slave data ports 1 and 2, TX macro.
	 */
	{
		unsigned bad = 0, written = 0;
		static const struct { uint16_t reg; uint32_t val; } master[] = {
			{ 0x1224, 0x50000 }, { 0x1228, 1 }, { 0x1234, 0xf0 }, { 0x1264, 0x50000 }, { 0x1268, 1 }, { 0x1274, 0xf0 },
			{ 0x1280, 1 }, { 0x1284, 1 },
			{ 0x1324, 0x30000 }, { 0x1328, 2 }, { 0x1334, 0xf0 }, { 0x1364, 0x30000 }, { 0x1368, 2 }, { 0x1374, 0xf0 },
			{ 0x1380, 1 }, { 0x1384, 1 }, { 0x1160, 1 }, { 0x1180, 1 }, { 0x1184, 1 },
		};
		uint32_t v;

		wr(swr + MIC_SWR_V2_IRQ_CLEAR, 0xffffffffu);
		for (size_t i = 0; i < sizeof(mic_cal_codec_clocks) / sizeof(mic_cal_codec_clocks[0]); i++) {
			bad += !mic_swr_write(1, mic_cal_codec_clocks[i].reg, mic_cal_codec_clocks[i].val);
			written++;
		}
		sleep_ms(2);
		for (size_t i = 0; i < sizeof(mic_cal_codec_analog) / sizeof(mic_cal_codec_analog[0]); i++) {
			bad += !mic_swr_write(1, mic_cal_codec_analog[i].reg, mic_cal_codec_analog[i].val);
			written++;
		}
		for (size_t i = 0; i < sizeof(mic_cal_slave_dp) / sizeof(mic_cal_slave_dp[0]); i++) {
			bad += !mic_swr_write(1, mic_cal_slave_dp[i].reg, mic_cal_slave_dp[i].val);
			written++;
		}
		for (size_t i = 0; i < sizeof(mic_cal_tx_macro) / sizeof(mic_cal_tx_macro[0]); i++) {
			wr(tx + mic_cal_tx_macro[i].reg, mic_cal_tx_macro[i].val);
		}
		if (level >= 5) {
			/* the VA macro too (its clock-gen sequence from the DT: FS counter bits 1:0 = 3, then bit 1 cleared; TOP_CFG0 b1) */
			wr(va + 0x004, 3);
			wr(va + 0x004, 1);
			for (size_t i = 0; i < sizeof(mic_cal_va_macro) / sizeof(mic_cal_va_macro[0]); i++) {
				wr(va + mic_cal_va_macro[i].reg, mic_cal_va_macro[i].val);
			}
		}
		settle();
		sleep_ms(50);
		tell("adsp: mic_hw 4: before the master's ports: bus irq %x status %x slave status %x link %x\n",
		    rd(swr + MIC_SWR_V2_IRQ_STATUS), rd(swr + MIC_SWR_V2_CMD_STATUS), rd(swr + MIC_SWR_SLV_STATUS),
		    rd(swr + MIC_SWR_V2_LINK_STATUS));
		if (option("adsp_mic_ports")) {
			for (size_t i = 0; i < sizeof(master) / sizeof(master[0]); i++) {
				wr(swr + master[i].reg, master[i].val);
			}
			settle();
			sleep_ms(20);
		}
		tell("adsp: mic_hw 4: replayed %u codec writes (%u not queued) + master ports + TX macro (%zu regs); readback: codec "
		    "ANA_CLK %s DIG_CLK %s MICB1 %s TX_CH2 %s; slave DP1 chan-en %s sinterval %s; master DP2 ctrl %x TX DEC2 ctl %x mux "
		    "%x %x; bus irq %x status %x\n", written, bad, sizeof(mic_cal_tx_macro) / sizeof(mic_cal_tx_macro[0]),
		    mic_swr_read(1, 0x3408, &v) ? "ok" : "-", mic_swr_read(1, 0x3409, &v) ? "ok" : "-",
		    mic_swr_read(1, 0x3022, &v) ? "ok" : "-", mic_swr_read(1, 0x300f, &v) ? "ok" : "-",
		    mic_swr_read(1, 0x120, &v) ? "ok" : "-", mic_swr_read(1, 0x122, &v) ? "ok" : "-", rd(swr + 0x1224),
		    rd(tx + 0x500), rd(tx + 0x110), rd(tx + 0x114), rd(swr + MIC_SWR_V2_IRQ_STATUS), rd(swr + MIC_SWR_V2_CMD_STATUS));
		if (level >= 5) {
			/*
			 * stage 5: the stream (drivers/soundwire/stream.c, qcom.c). Slave data port 1 (the WCD939x's ADC 1/2: simple port,
			 * 48 kHz = a 4th of the frame rate 9.6 MHz / (50 x 16), 16 bits, 2 channels, lane 1) and the master's port 1,
			 * every parameter written into the bank that is not in use (1; the master is on 0), the slave's port prepared,
			 * then the broadcast bank switch; then the same into bank 0 so that both banks agree.
			 */
			uint32_t dp = rec_ios ? 2 : 1, mask = rec_ios ? 4 : 3;  /* (for iOS: the test recipe's values) */
			const uint32_t bps = 16;

			/* (the handset mic = ADC2 = ch id 0x30 = the DT's port 2, channel mask 4: adsp_mic_dp=2 adsp_mic_mask=4) */
			PE_parse_boot_argn("adsp_mic_dp", &dp, sizeof(dp));
			PE_parse_boot_argn("adsp_mic_mask", &mask, sizeof(mask));
			uint32_t lane = rec_ios || dp == 1 ? 1 : 0;

			PE_parse_boot_argn("adsp_mic_lane", &lane, sizeof(lane));
			/* HyperOS: the master's ports are numbered one above the slave's (master 2 lane 1 = slave 1 lane 1) */
			uint32_t mdp = dp, mmask = mask;

			PE_parse_boot_argn("adsp_mic_mdp", &mdp, sizeof(mdp));
			mmask = mask;
			PE_parse_boot_argn("adsp_mic_mmask", &mmask, sizeof(mmask));
			const uint32_t m_base = 0x1124 + 0x100 * (mdp - 1), s_base = 0x100 * dp;
			uint32_t bank = rd(swr + 0x104c) & 1, ps = 0;
			bool prepared = false, replica = option("adsp_mic_m");

			tell("adsp: mic_hw 5: bus bank %u, slave DP1 before: ctl %x blk1 %x sample %x/%x lane %x chan %x/%x\n", bank,
			    mic_swr_read(1, s_base + 0x05, &v) ? v : 0xee, mic_swr_read(1, s_base + 0x03, &v) ? v : 0xee,
			    mic_swr_read(1, s_base + 0x22, &v) ? v : 0xee, mic_swr_read(1, s_base + 0x32, &v) ? v : 0xee,
			    mic_swr_read(1, s_base + 0x28, &v) ? v : 0xee, mic_swr_read(1, s_base + 0x20, &v) ? v : 0xee,
			    mic_swr_read(1, s_base + 0x30, &v) ? v : 0xee);
			/* pass 0 = sdw_prepare_stream (parameters, no channels, prepare, switch), pass 1 = sdw_enable_stream (channels on
			 * in the other bank, switch), pass 2 = the same into the bank now unused, so that both agree (no switch) */
			for (unsigned pass = 0; pass < 3; pass++) {
				uint32_t b = pass == 1 ? bank : !bank;          /* the bank not in use at that time */
				uint32_t sb = 0x10 * b;                         /* slave bank offset */
				uint32_t en = pass == 0 ? 0 : mask;

				if (pass == 1) {
					bank = !bank;           /* (the bus is on the other bank since pass 0's switch) */
					b = !bank;
					sb = 0x10 * b;
				} else if (pass == 2) {
					bank = !bank;
					b = !bank;
					sb = 0x10 * b;
				}
				if (!replica) {
					wr(swr + m_base + 0x8, bps - 1);                /* BLOCK_CTRL_1: word length - 1 (not banked) */
					wr(swr + m_base + 0x40 * b, 3u | (pass == 0 ? 0 : mmask) << 24);   /* PORT_CTRL: interval 4 (3), offsets 0, channels */
					wr(swr + m_base + 0x40 * b + 4, lane);          /* PORT_CTRL_2: lane */
					wr(swr + m_base + 0x40 * b + 0x10, 0xf0);       /* HCTRL: stop 15, start 0 */
				}
				/* (adsp_mic_m=1: the master's ports as HyperOS has them -- adsp_mic_ports=1 -- and both slave ports 1 and 2) */
				for (uint32_t d = dp; d <= dp; d++) {
					uint32_t sbase = 0x100 * d;

					if (pass == 0) {
						mic_swr_write(1, sbase + 0x03, bps - 1);
					}
					mic_swr_write(1, sbase + 0x22 + sb, 3);        /* SAMPLECTRL1: interval - 1 */
					mic_swr_write(1, sbase + 0x24 + sb, 0);        /* OFFSETCTRL1 */
					mic_swr_write(1, sbase + 0x28 + sb, lane);     /* LANECTRL */
					if (pass != 0) {
						mic_swr_write(1, sbase + 0x20 + sb, en);  /* CHANNELEN of that bank */
					}
					if (pass == 0) {
						/* prepare: channels, then wait for the status to clear (simple channel-prepare state machine) */
						mic_swr_write(1, sbase + 0x05, mask);
						for (unsigned i = 0; i < 100; i++) {
							if (mic_swr_read(1, sbase + 0x04, &ps) && ps == 0) {
								prepared = true;
								break;
							}
							sleep_ms(1);
						}
					}
				}
				settle();
				if (pass < 2) {
					/* the bank switch: a broadcast write of the frame shape into the next bank's SCP_FrameCtrl */
					wr(swr + MIC_SWR_V2_IRQ_CLEAR, 0xffffffffu);
					wr(swr + MIC_SWR_V2_CLK_CTRL, 1);
					wr(swr + 0x5020, (0x60u + 0x10 * !bank) | 0xfu << 16 | 15u << 20 | 0x0fu << 24);
					for (unsigned i = 0; i < 100 && (rd(swr + 0x104c) & 1) == bank; i++) {
						sleep_ms(1);
					}
					sleep_ms(5);
					tell("adsp: mic_hw 5: pass %u: prepare %s (status %x), bank switch: bus bank now %u, irq %x, link %x\n",
					    pass, prepared ? "done" : "NOT DONE", ps, rd(swr + 0x104c) & 1, rd(swr + MIC_SWR_V2_IRQ_STATUS),
					    rd(swr + MIC_SWR_V2_LINK_STATUS));
				}
			}
			if (option("adsp_mic_watch")) {
				/* the master's status block twice, 200 ms apart: which words change while the stream runs */
				uint32_t a[44], c[44];
				char line[400];
				int at = 0;

				for (unsigned i = 0; i < 44; i++) {
					a[i] = rd(swr + 0x5000 + 4 * i);
				}
				sleep_ms(200);
				for (unsigned i = 0; i < 44; i++) {
					c[i] = rd(swr + 0x5000 + 4 * i);
				}
				for (unsigned i = 0; i < 44; i++) {
					if (a[i] || c[i]) {
						at += snprintf(line + at, sizeof(line) - (size_t)at, " %x:%x%s%x", 0x5000 + 4 * i, a[i], a[i] != c[i] ? "->" : "=", c[i]);
					}
				}
				tell("adsp: mic_hw 5: status block 0x5000..: %s\n", line);
				tell("adsp: mic_hw 5: DP%u ctl regs: %x %x %x %x, flags 1n80 %x 1n84 %x; MCP status %x frame %x bus %x\n", dp,
				    rd(swr + 0x1124 + 0x100 * (dp - 1)), rd(swr + 0x1128 + 0x100 * (dp - 1)), rd(swr + 0x112c + 0x100 * (dp - 1)),
				    rd(swr + 0x1134 + 0x100 * (dp - 1)), rd(swr + 0x1180 + 0x100 * (dp - 1)), rd(swr + 0x1184 + 0x100 * (dp - 1)),
				    rd(swr + 0x104c), rd(swr + 0x105c), rd(swr + 0x1048));
			}
			tell("adsp: mic_hw 5: slave DP1 after: ctl %x blk1 %x sample %x/%x lane %x chan %x/%x; master DP1 ctrl %x/%x ctrl2 "
			    "%x hctrl %x blk1 %x\n",
			    mic_swr_read(1, s_base + 0x05, &v) ? v : 0xee, mic_swr_read(1, s_base + 0x03, &v) ? v : 0xee,
			    mic_swr_read(1, s_base + 0x22, &v) ? v : 0xee, mic_swr_read(1, s_base + 0x32, &v) ? v : 0xee,
			    mic_swr_read(1, s_base + 0x28, &v) ? v : 0xee, mic_swr_read(1, s_base + 0x20, &v) ? v : 0xee,
			    mic_swr_read(1, s_base + 0x30, &v) ? v : 0xee, rd(swr + m_base), rd(swr + m_base + 0x40),
			    rd(swr + m_base + 4), rd(swr + m_base + 0x10), rd(swr + m_base + 8));
		}
		/* the values themselves */
		{
			static const uint16_t looks[] = { 0x3408, 0x3409, 0x3022, 0x300f, 0x3410, 0x120, 0x122, 0x128, 0x220 };
			char line[300];
			int at = 0;

			for (size_t i = 0; i < sizeof(looks) / sizeof(looks[0]); i++) {
				bool ok = mic_swr_read(1, looks[i], &v);

				at += snprintf(line + at, sizeof(line) - (size_t)at, " %x=%x%s", looks[i], v, ok ? "" : "?");
			}
			tell("adsp: mic_hw 4: codec registers:%s\n", line);
		}
	}
}

/* (2026-11-11) one write of hakios.adsp_mic_seq.h: dev 0 = TX macro, 1 = VA macro, 2 = the WCD939x over SoundWire */
static bool
mic_seq_write(uint8_t dev, uint16_t reg, uint8_t val)
{
	if (dev == 0 && mic_tx_base) {
		wr(mic_tx_base + reg, val);
		return true;
	}
	if (dev == 1 && mic_va_base) {
		wr(mic_va_base + reg, val);
		return true;
	}
	if (dev == 2 && mic_swr_base) {
		return mic_swr_write(1, reg, val);
	}
	return false;
}

static void
rec_try(uint32_t src_port)
{
	uint32_t core = PRM_HW_CORE_LPASS, dcodec = 2, list[5 + REC_PARTS], list_size, subgraphs = 0, handle = 0, secs = 3;
	uint32_t asked = 0, read0, peak = 0, nonzero = 0, buffers_looked = 0;
	uint64_t sum = 0, samples = 0, began;
	bool voted[2], clocked[2], opened = false, started = false;
	static vm_offset_t memory;

	announce("record from the handset mic's graph (votes, TX/VA clocks, SMMU, shared memory, open, calibration, start, "
	    "read buffers)");
	PE_parse_boot_argn("adsp_rec_secs", &secs, sizeof(secs));
	secs = MIN(MAX(secs, 1u), 10u);
	list[0] = GPR_APM_IID;
	list[1] = APM_PARAM_ID_SUB_GRAPH_LIST;
	for (unsigned p = 0; p < REC_PARTS; p++) {
		if (adsp_rec_graph_parts[p].to == 0) {
			list[5 + subgraphs++] = adsp_rec_graph_parts[p].subgraph;
		}
	}
	list[4] = subgraphs;
	list[2] = 4 + 4 * subgraphs;
	list_size = (16 + list[2] + 7) & ~7u;

	/* 2026-11-10: Android votes the LPASS core (1) through parameter 0x08001a6e, and only the dcodec (2) through 0x08001032 */
	prm_command(PRM_CMD_REQUEST_HW_RSC, 0x08001a6eu, &core, 1, "rec: the LPASS core voted for through 0x8001a6e (as Android)");
	voted[0] = prm_command(PRM_CMD_REQUEST_HW_RSC, PARAM_ID_RSC_HW_CORE, &core, 1, "rec: the LPASS core voted for");
	voted[1] = prm_command(PRM_CMD_REQUEST_HW_RSC, PARAM_ID_RSC_HW_CORE, &dcodec, 1, "rec: the LPASS audio (dcodec) voted for");
	{
		uint32_t tx_clock[5] = { 1, CLOCK_TX_CORE_MCLK, CODEC_MCLK, 1, 0 }, va_clock[5] = { 1, CLOCK_VA_CORE_MCLK, CODEC_MCLK, 1, 0 };

		clocked[0] = prm_command(PRM_CMD_REQUEST_HW_RSC, PARAM_ID_RSC_AUDIO_HW_CLK, tx_clock, 5, "rec: tx_core_clk at 19.2 MHz");
		clocked[1] = prm_command(PRM_CMD_REQUEST_HW_RSC, PARAM_ID_RSC_AUDIO_HW_CLK, va_clock, 5, "rec: va_core_clk at 19.2 MHz");
	}
	if (voted[0] && voted[1] && clocked[0] && clocked[1]) {
		uint32_t level = 0;

		uint32_t extra = 0;

		PE_parse_boot_argn("adsp_mic_clk", &extra, sizeof(extra));
		if (extra & 1) {
			uint32_t c[5] = { 1, 0x312, CODEC_MCLK, 1, 0 };           /* rx_core_tx_clk (RXTX codec DMA's side) */

			prm_command(PRM_CMD_REQUEST_HW_RSC, PARAM_ID_RSC_AUDIO_HW_CLK, c, 5, "rec: rx_core_tx_clk (0x312) at 19.2 MHz");
		}
		if (extra & 2) {
			uint32_t c[5] = { 1, 0x30e, 22579200, 1, 0 };             /* rx_core_clk */

			prm_command(PRM_CMD_REQUEST_HW_RSC, PARAM_ID_RSC_AUDIO_HW_CLK, c, 5, "rec: rx_core_clk (0x30e) at 22.5792 MHz");
		}
		level = (rec_ios || rec_voice) ? 5 : 0;
		PE_parse_boot_argn("adsp_mic_hw", &level, sizeof(level));
		mic_hw(level);
	}
	if (rec_voice) {
		rec_own_smmu = false;   /* (12-09 ims11: a call's graphs read nothing into our memory) */
		goto voice_hw;
	}
	if (memory == 0 &&
	    kmem_alloc(kernel_map, &memory, PLAY_BYTES, KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		memory = 0;
		tell("adsp: %u: rec: no memory\n", step);
		goto down;
	}
	/* a pattern the DSP overwrites: what comes back unchanged was never written */
	for (uint32_t i = 0; i < PLAY_BYTES / 2; i++) {
		((int16_t *)memory)[i] = 0x5a5a;
	}
	flush_dcache64((addr64_t)memory, PLAY_BYTES, FALSE);
	settle();
	/* (for iOS, beside the speakers: our pages join the speakers' mapping, 64 KB further on) */
	rec_dsp_base = PLAY_DSP_ADDRESS;
	rec_own_smmu = false;
	if (rec_ios && play_smmu_add(memory, 0x10000)) {
		rec_dsp_base += 0x10000;
		tell("adsp: %u: rec: the memory joins the speakers' SMMU mapping (the DSP's %#llx)\n", step, rec_dsp_base);
	} else if (play_smmu_on(memory)) {
		rec_own_smmu = true;
	} else {
		goto down;
	}
	{
		uint32_t map[5] = { 3u | 1u << 16, 0, (uint32_t)rec_dsp_base, (uint32_t)(rec_dsp_base >> 32), PLAY_BYTES };

		if (!gpr_ask(src_port, GPR_APM_IID, APM_CMD_SHARED_MEM_MAP_REGIONS, map, sizeof(map), 2000) ||
		    gpr.opcode != APM_CMD_RSP_SHARED_MEM_MAP_REGIONS || gpr.length < 4) {
			tell("adsp: %u: rec: the shared memory NOT MAPPED (answer %#x)\n", step, gpr.opcode);
			goto down;
		}
		handle = gpr.words[0];
		tell("adsp: %u: rec: the shared memory mapped on the APM: handle %#x\n", step, handle);
	}
voice_hw:
	;
	/* (2026-11-11) adsp_mic_android_swr=1: the SoundWire data ports as HyperOS has them while recording (patch-swr-android.py) */
	uint32_t android_swr = 1;       /* (default on since 2026-11-11: the microphone records with it) */

	PE_parse_boot_argn("adsp_mic_android_swr", &android_swr, sizeof(android_swr));
	if (android_swr && mic_swr_base) {
		static const uint32_t master[][2] = {
			{ 0x101c, 0x0005000f }, { 0x105c, 0x0005000f },         /* FRAME_CTRL banks 0/1: 50 x 16, SSP field 5 */
			{ 0x122c, 0 }, { 0x132c, 0 },                           /* BLOCK_CTRL_1 ports 2/3: word length 1 bit */
			{ 0x1224, 0x05000003 }, { 0x1264, 0x05000003 },         /* port 2 banks 0/1: channels 0+2, interval 3 */
			{ 0x1228, 1 }, { 0x1268, 1 }, { 0x1234, 0xf0 }, { 0x1274, 0xf0 },   /* lane 1, HCTRL 0xf0 (2026-11-12: was lane 0 = the control lane) */
			{ 0x1324, 0x03000003 }, { 0x1364, 0x03000003 },         /* port 3 banks 0/1: channels 0+1, interval 3 */
			{ 0x1328, 2 }, { 0x1368, 2 }, { 0x1334, 0xf0 }, { 0x1374, 0xf0 },   /* lane 2, HCTRL 0xf0 */
		};
		static const uint32_t slave[][2] = {
			{ 0x103, 0 }, { 0x203, 0 },                             /* DP1 / DP2 BlockCtrl1: word length 1 bit */
			{ 0x122, 3 }, { 0x132, 3 }, { 0x124, 0 }, { 0x134, 0 }, { 0x128, 1 }, { 0x138, 1 },   /* DP1: interval 4, lane 1 */
			{ 0x222, 3 }, { 0x232, 3 }, { 0x224, 0 }, { 0x234, 0 }, { 0x228, 2 }, { 0x238, 2 },   /* DP2: interval 4, lane 2 */
		};
		unsigned bad = 0;
		uint32_t v = 0;

		for (unsigned i = 0; i < sizeof(master) / sizeof(master[0]); i++) {
			wr(mic_swr_base + master[i][0], master[i][1]);
		}
		for (unsigned i = 0; i < sizeof(slave) / sizeof(slave[0]); i++) {
			bad += !mic_swr_write(1, slave[i][0], slave[i][1]);
		}
		/* (2026-11-12, patch-swr-div2.py) port 2 lane / HCTRL overrides, and the codec's "host clock halved" flag */
		{
			uint32_t p2lane = 2, p2hctrl = 0xffffffff, div2 = 1;   /* (2026-11-12) lane 2 DEFAULT: the user heard their own voice (logs/mic-beep-loud.wav); lane 1 = no buffers, 0xffffffff = leave */

			PE_parse_boot_argn("adsp_mic_p2lane", &p2lane, sizeof(p2lane));
			PE_parse_boot_argn("adsp_mic_p2hctrl", &p2hctrl, sizeof(p2hctrl));
			PE_parse_boot_argn("adsp_mic_div2", &div2, sizeof(div2));
			if (p2lane != 0xffffffff) {
				wr(mic_swr_base + 0x1228, p2lane);
				wr(mic_swr_base + 0x1268, p2lane);
			}
			if (p2hctrl != 0xffffffff) {
				wr(mic_swr_base + 0x1234, p2hctrl);
				wr(mic_swr_base + 0x1274, p2hctrl);
			}
			if (div2 == 1 || div2 == 2) {
				bad += !mic_swr_write(1, 0xe0, 1);
			}
			if (div2 == 1 || div2 == 3) {
				bad += !mic_swr_write(1, 0xf0, 1);
			}
			v = 0xee;
			mic_swr_read(1, 0xe0, &v);
			tell("adsp: %u: rec: port 2 lane %x hctrl %x; codec host-clock-div2 (mode %u): bank0 %x bank1 %x\n", step,
			    rd(mic_swr_base + 0x1228), rd(mic_swr_base + 0x1234), div2, v, mic_swr_read(1, 0xf0, &v) ? v : 0xee);
		}
		/* DP2 prepared (as stage 5 prepares DP1), then the channels of both ports on in both banks */
		bad += !mic_swr_write(1, 0x205, 3);
		for (unsigned i = 0; i < 100; i++) {
			if (mic_swr_read(1, 0x204, &v) && v == 0) {
				break;
			}
			sleep_ms(1);
		}
		bad += !mic_swr_write(1, 0x120, 3) + !mic_swr_write(1, 0x130, 3) + !mic_swr_write(1, 0x220, 3) + !mic_swr_write(1, 0x230, 3);
		sleep_ms(5);
		tell("adsp: %u: rec: SoundWire ports as HyperOS (%u writes refused): master bank %u frame %x port2 %x/%x port3 %x/%x lane %x; "
		    "slave DP1 blk %x ch %x lane %x, DP2 blk %x ch %x lane %x prep-status %x\n", step, bad, rd(mic_swr_base + 0x104c) & 1,
		    rd(mic_swr_base + 0x101c + 0x40 * (rd(mic_swr_base + 0x104c) & 1)), rd(mic_swr_base + 0x1224), rd(mic_swr_base + 0x122c),
		    rd(mic_swr_base + 0x1324), rd(mic_swr_base + 0x132c), rd(mic_swr_base + 0x1228) << 4 | rd(mic_swr_base + 0x1328),
		    mic_swr_read(1, 0x103, &v) ? v : 0xee, mic_swr_read(1, 0x120, &v) ? v : 0xee, mic_swr_read(1, 0x128, &v) ? v : 0xee,
		    mic_swr_read(1, 0x203, &v) ? v : 0xee, mic_swr_read(1, 0x220, &v) ? v : 0xee, mic_swr_read(1, 0x228, &v) ? v : 0xee,
		    mic_swr_read(1, 0x204, &v) ? v : 0xee);
	}
	/* (2026-11-11) adsp_mic_android_cdc (default on): the codec's microphone-path registers as HyperOS (patch-cdc-android.py) */
	{
		uint32_t android_cdc = 1;

		PE_parse_boot_argn("adsp_mic_android_cdc", &android_cdc, sizeof(android_cdc));
		if (android_cdc && mic_swr_base) {
			static const uint16_t cdc[][2] = {
				{ 0x306b, 0xfa }, { 0x306c, 0x01 }, { 0x306e, 0xfa }, { 0x306f, 0x01 },     /* MICB1/2_TEST_CTL_1/2 */
				{ 0x3071, 0xfa }, { 0x3072, 0x81 }, { 0x3074, 0xfa }, { 0x3075, 0x81 },     /* MICB3/4_TEST_CTL_1/2 */
				{ 0x308f, 0xfa },                                                           /* TX_3_4_TEST_BLK_EN2 */
				{ 0x31df, 0x08 }, { 0x31e1, 0x14 },                                         /* TX_COM FE ICTRL */
				{ 0x3417, 0x1f },                                                           /* CDC_ANA_TX_CLK_CTL */
				{ 0x345b, 0x06 },                                                           /* CDC_DMIC_CTL */
				{ 0x3127, 0x24 }, { 0x3128, 0x09 },                                         /* TX_NEW_CH12/CH34_MUX */
			};
			unsigned bad = 0;
			uint32_t m12 = 0, m34 = 0, dmic = 0, clk = 0;

			for (unsigned i = 0; i < sizeof(cdc) / sizeof(cdc[0]); i++) {
				bad += !mic_swr_write(1, cdc[i][0], cdc[i][1]);
			}
			sleep_ms(5);
			tell("adsp: %u: rec: codec mic path as HyperOS (%u writes refused): CH12_MUX %x CH34_MUX %x DMIC_CTL %x ANA_TX_CLK %x\n",
			    step, bad, mic_swr_read(1, 0x3127, &m12) ? m12 : 0xee, mic_swr_read(1, 0x3128, &m34) ? m34 : 0xee,
			    mic_swr_read(1, 0x345b, &dmic) ? dmic : 0xee, mic_swr_read(1, 0x3417, &clk) ? clk : 0xee);
		}
	}
	uint32_t mic_seq = 1;

	PE_parse_boot_argn("adsp_mic_seq", &mic_seq, sizeof(mic_seq));
	if (mic_seq) {
		unsigned bad = 0;

		for (size_t i = 0; i < sizeof(mic_seq_pre) / sizeof(mic_seq_pre[0]); i++) {
			bad += !mic_seq_write(mic_seq_pre[i].dev, mic_seq_pre[i].reg, mic_seq_pre[i].val);
			sleep_us(100);
		}
		tell("adsp: %u: rec: HyperOS's %zu writes before the graph opens replayed (%u failed)\n", step,
		    sizeof(mic_seq_pre) / sizeof(mic_seq_pre[0]), bad);
	}
	if (rec_voice) {
		voice_graphs(src_port);         /* (12-09 ims11) a call's graphs instead of the record graph */
		goto down;
	}
	if (!(opened = graph_command(src_port, APM_CMD_GRAPH_OPEN, "rec: open", adsp_rec_graph_open, sizeof(adsp_rec_graph_open)))) {
		goto down;
	}
	{
		/* whole parameters ({instance, parameter, bytes, error} + data padded to 8 bytes), a piece at a time (2026-11-10) */
		const uint32_t *w = adsp_rec_graph_cfg;
		uint32_t total = sizeof(adsp_rec_graph_cfg) / 4, at = 0, pieces = 0, bad = 0, largest = 0;

		while (at < total) {
			uint32_t end = at;

			while (end + 4 <= total) {
				uint32_t words = 4 + ((w[end + 2] + 7) / 8) * 2;

				if (end > at && (end + words - at) * 4 > 1600) {
					break;
				}
				end += words;
			}
			if (end > total || end == at) {
				end = total;
			}
			if ((end - at) * 4 > largest) {
				largest = (end - at) * 4;
			}
			bad += !graph_command(src_port, APM_CMD_SET_CFG, "rec: calibration and tags (a piece)", w + at, (end - at) * 4);
			pieces++;
			at = end;
		}
		tell("adsp: %u: rec: calibration and tags in %u pieces (the largest %u bytes): %u not taken\n", step, pieces, largest, bad);
	}
	{
		uint32_t off[(sizeof(rec_logging) / sizeof(rec_logging[0])) * 6];

		for (unsigned m = 0; m < sizeof(rec_logging) / sizeof(rec_logging[0]); m++) {
			uint32_t *p = off + 6 * m;

			p[0] = rec_logging[m];
			p[1] = PARAM_ID_MODULE_ENABLE;
			p[2] = 4;
			p[3] = 0;
			p[4] = 0;
			p[5] = 0;
		}
		graph_command(src_port, APM_CMD_SET_CFG, "rec: the data logging modules off", off, sizeof(off));
	}
	{
		/* the PCM converter's and encoder's output: {fixed point, PCM, 17 bytes} + {16 bits, LSB aligned, 16, q15, little
		 * endian, interleaved (1), 0, 1 channel, FL} -- as mainline's audioreach_pcm_set_media_format() for a capture */
		uint32_t of[2 * (4 + 8)];

		for (unsigned m = 0; m < 2; m++) {
			uint32_t *p = of + 12 * m;

			p[0] = m == 0 ? 0x46f4u : 0x46f5u;
			p[1] = PARAM_ID_PCM_OUTPUT_FORMAT_CFG;
			p[2] = 30;
			p[3] = 0;
			p[4] = 1;
			p[5] = 0x09001000u;
			p[6] = 18;
			p[7] = 16u | 1u << 16;
			p[8] = 16u | 15u << 16;
			p[9] = 1u | 1u << 16;
			p[10] = 0u | 2u << 16;          /* 2 channels: FL, FR (as Android) */
			p[11] = 1u | 2u << 8;
		}
		graph_command(src_port, APM_CMD_SET_CFG, "rec: the PCM converter's and encoder's output format", of, sizeof(of));
	}
	{
		/* as Android's HAL sets them before prepare: the codec DMA source (0x43af) 48 kHz, 24 bits, 4 channels, fixed point;
		 * its interface LPAIF_RXTX (1) TX3 (4), channels 0x1e (DEC1..DEC4); the MFC (0x46f9) out 48 kHz 16 bits FL FR */
		static const uint32_t hw[] = {
			0x43af, 0x08001017, 12, 0, 48000, 24u | 4u << 16, 1, 0,
			0x43af, 0x08001063, 12, 0, 1, 4, 0x1e, 0,
			0x46f9, 0x08001024, 12, 0, 48000, 16u | 2u << 16, 1u | 2u << 16, 0,
		};

		graph_command(src_port, APM_CMD_SET_CFG, "rec: the endpoint and the MFC as Android sets them", hw, sizeof(hw));
	}
	if (!graph_command(src_port, APM_CMD_GRAPH_PREPARE, "rec: prepare", list, list_size) ||
	    !(started = graph_command(src_port, APM_CMD_GRAPH_START, "rec: start", list, list_size))) {
		goto down;
	}
	/* (2026-11-11) adsp_mic_seq: HyperOS's writes of START .. +400 ms, each at its own time (0.1 ms units) */
	if (mic_seq) {
		uint64_t base = now_us();
		unsigned bad = 0;

		for (size_t i = 0; i < sizeof(mic_seq_post) / sizeof(mic_seq_post[0]); i++) {
			while (now_us() - base < (uint64_t)mic_seq_post[i].t * 100) {
				sleep_us(100);
			}
			bad += !mic_seq_write(mic_seq_post[i].dev, mic_seq_post[i].reg, mic_seq_post[i].val);
		}
		tell("adsp: %u: rec: HyperOS's %zu writes after START replayed in %llu ms (%u failed)\n", step,
		    sizeof(mic_seq_post) / sizeof(mic_seq_post[0]), (now_us() - base) / 1000, bad);
	}
	/* (2026-11-11) adsp_rec_swrdump=1: the SoundWire master's registers 100 ms after START (Android comparison) */
	{
		uint32_t swrdump = 0;

		PE_parse_boot_argn("adsp_rec_swrdump", &swrdump, sizeof(swrdump));
		if (swrdump && mic_swr_base) {
			char line[300];
			size_t n = 0;
			unsigned nz = 0;

			sleep_ms(100);
			for (uint32_t off = 0; off < 0x6200; off += 4) {
				uint32_t v;

				if (off == 0x5040) {
					continue;
				}
				v = rd(mic_swr_base + off);
				if (v == 0) {
					continue;
				}
				nz++;
				n += snprintf(line + n, sizeof(line) - n, " %x=%x", off, v);
				if (n > 220) {
					tell("adsp: swrdump%s\n", line);
					n = 0;
				}
			}
			if (n) {
				tell("adsp: swrdump%s\n", line);
			}
			tell("adsp: swrdump: %u non-zero registers of the SoundWire master\n", nz);
			/* (2026-11-12) the codec's own SoundWire registers, the list of logs/android-mic/swrslave-rec.txt */
			{
				static const uint16_t ranges[][2] = {
					{ 0x40, 0x46 }, { 0x4a, 0x4a }, { 0x60, 0x60 }, { 0x70, 0x70 }, { 0xd0, 0xd0 }, { 0xe0, 0xe0 },
					{ 0xf0, 0xf0 }, { 0x100, 0x105 }, { 0x120, 0x128 }, { 0x130, 0x138 }, { 0x200, 0x205 },
					{ 0x220, 0x228 }, { 0x230, 0x238 }, { 0x2000, 0x2009 },
				};

				n = 0;
				for (unsigned i = 0; i < sizeof(ranges) / sizeof(ranges[0]); i++) {
					for (uint32_t reg = ranges[i][0]; reg <= ranges[i][1]; reg++) {
						uint32_t v = 0;

						if (!mic_swr_read(1, reg, &v)) {
							v = 0xeee;
						}
						n += snprintf(line + n, sizeof(line) - n, " %x=%x", reg, v);
						if (n > 220) {
							tell("adsp: slvdump%s\n", line);
							n = 0;
						}
					}
				}
				if (n) {
					tell("adsp: slvdump%s\n", line);
				}
			}
		}
	}
	/* (2026-11-11) adsp_rec_cdcdump=1: the codec's registers while recording (Android comparison) */
	if (option("adsp_rec_cdcdump") && mic_swr_base) {
		char line[300];
		size_t n = 0;
		unsigned nz = 0, refused = 0;

		sleep_ms(100);
		for (uint32_t reg = 0x3000; reg <= 0x35a6; reg++) {
			uint32_t v = 0;

			if (!mic_swr_read(1, reg, &v)) {
				refused++;
				n += snprintf(line + n, sizeof(line) - n, " %x=ee", reg);
			} else if (v != 0) {
				nz++;
				n += snprintf(line + n, sizeof(line) - n, " %x=%x", reg, v & 0xff);
			}
			if (n > 220) {
				tell("adsp: cdcdump%s\n", line);
				n = 0;
			}
		}
		if (n) {
			tell("adsp: cdcdump%s\n", line);
		}
		tell("adsp: cdcdump: %u non-zero, %u refused, of 0x3000-0x35a6\n", nz, refused);
	}
	/* (adsp_rec_wav=N) N seconds of channel 0 kept for the listening check */
	int16_t *wav = NULL;
	uint32_t wav_n = 0, wav_max = 0, wav_copied = 0, wav_secs = 0;

	PE_parse_boot_argn("adsp_rec_wav", &wav_secs, sizeof(wav_secs));
	if (wav_secs > 0 && wav_secs <= 10) {
		wav_max = 48000u * wav_secs;
		wav = kalloc_data(wav_max * sizeof(int16_t), Z_WAITOK | Z_ZERO);
	}
	/* buffers asked for: four in flight, another for each that comes back */
	read0 = gpr.read;
	began = now_us();
	while (rec_ios ? rec_ios_goes() : now_us() - began < secs * 1000000ull) {
		while (asked - (gpr.read - read0) < 4) {
			uint64_t address = rec_dsp_base + 4096 * (asked % PLAY_PERIODS);
			uint32_t buffer[8] = { (uint32_t)address, (uint32_t)(address >> 32), handle, REC_PERIOD_BYTES, 0, 0, 0, 0 };   /* + the metadata buffer block (none), as Android sends: 2026-11-10 */

			gpr_ask(src_port, REC_RD_EP_IID, DATA_CMD_RD_SH_MEM_EP_DATA_BUFFER_V2, buffer, sizeof(buffer), 0);
			asked++;
		}
		sleep_ms(2);
		/* (adsp_rec_wav) channel 0 of each buffer that came back, in order */
		while ((wav != NULL || rec_ios) && wav_copied < gpr.read - read0) {
			const int16_t *src = (const int16_t *)(memory + 4096 * (wav_copied % PLAY_PERIODS));

			flush_dcache64((addr64_t)(vm_offset_t)src, REC_PERIOD_BYTES, FALSE);
			for (uint32_t i = 0; i < REC_PERIOD_BYTES / 4 && wav_n < wav_max; i++) {
				wav[wav_n++] = src[2 * i];
			}
			if (rec_ios) {
				rec_ring_put(src);
			}
			wav_copied++;
		}
		if (asked > 4 && gpr.read == read0 && now_us() - began > 1000000) {
			break;          /* a second and nothing back */
		}
	}
	if (wav != NULL) {
		static const char b64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
		const uint8_t *by = (const uint8_t *)wav;
		uint32_t bytes = wav_n * 2;
		char out[80];

		tell("adsp: wav begin %u 48000 1\n", wav_n);
		for (uint32_t at = 0; at < bytes; at += 57) {
			uint32_t n = MIN(57u, bytes - at), o = 0;

			for (uint32_t k = 0; k < n; k += 3) {
				uint32_t v = (uint32_t)by[at + k] << 16 | (k + 1 < n ? (uint32_t)by[at + k + 1] << 8 : 0) |
				    (k + 2 < n ? by[at + k + 2] : 0);
				out[o++] = b64[v >> 18 & 63];
				out[o++] = b64[v >> 12 & 63];
				out[o++] = k + 1 < n ? b64[v >> 6 & 63] : '=';
				out[o++] = k + 2 < n ? b64[v & 63] : '=';
			}
			out[o] = 0;
			tell("adsp: wav %s\n", out);
		}
		tell("adsp: wav end\n");
		kfree_data(wav, wav_max * sizeof(int16_t));
		wav = NULL;
	}
	{
		uint32_t done = gpr.read - read0;
		uint64_t ms = (now_us() - began) / 1000;

		/* the samples of the buffers that came back (all of the memory's periods once it has gone round) */
		for (uint32_t b = 0; b < MIN(done, (uint32_t)PLAY_PERIODS); b++) {
			const int16_t *s = (const int16_t *)(memory + 4096 * b);

			flush_dcache64((addr64_t)(vm_offset_t)s, REC_PERIOD_BYTES, FALSE);
			buffers_looked++;
			for (uint32_t i = 0; i < REC_PERIOD_BYTES / 2; i++) {
				uint32_t a = (uint32_t)(s[i] < 0 ? -s[i] : s[i]);

				peak = MAX(peak, a);
				sum += a;
				nonzero += s[i] != 0 && s[i] != 0x5a5a;
				samples++;
			}
		}
		tell("adsp: %u: rec: %u buffers asked, %u FILLED (%u not ok, the last status %#x, %u bytes) in %llu ms, %llu bytes in "
		    "all: %s\n", step, asked, done, gpr.read_bad, gpr.read_status, gpr.read_bytes, ms, gpr.read_total,
		    done == 0 ? "THE DSP GAVE NOTHING BACK" : done * 20 + 300 >= ms && done * 20 <= ms + 300 ?
		    "THE DSP RECORDS IN REAL TIME" : "at a rate that is not 48 kHz");
		if (buffers_looked != 0) {
			tell("adsp: %u: rec: in %u buffers: peak %u of 32768, average level %llu, %u samples not zero (the first: %d %d %d %d)\n",
			    step, buffers_looked, peak, samples ? sum / samples : 0, nonzero, ((int16_t *)memory)[0], ((int16_t *)memory)[1],
			    ((int16_t *)memory)[2], ((int16_t *)memory)[3]);
		}
	}
down:
	if (started) {
		graph_command(src_port, APM_CMD_GRAPH_STOP, "rec: stop", list, list_size);
	}
	if (opened) {
		graph_command(src_port, APM_CMD_GRAPH_CLOSE, "rec: close", list, list_size);
	}
	if (handle != 0) {
		gpr_ask(src_port, GPR_APM_IID, APM_CMD_SHARED_MEM_UNMAP_REGIONS, &handle, sizeof(handle), 2000);
	}
	if (rec_own_smmu) {
		play_smmu_off();
	}
	if (rec_ios) {
		return;         /* (the votes and clocks stay: the speakers may be playing) */
	}
	if (clocked[1]) {
		prm_command(PRM_CMD_RELEASE_HW_RSC, PARAM_ID_RSC_AUDIO_HW_CLK, (const uint32_t[2]){ 1, CLOCK_VA_CORE_MCLK }, 2,
		    "rec: va_core_clk let go");
	}
	if (clocked[0]) {
		prm_command(PRM_CMD_RELEASE_HW_RSC, PARAM_ID_RSC_AUDIO_HW_CLK, (const uint32_t[2]){ 1, CLOCK_TX_CORE_MCLK }, 2,
		    "rec: tx_core_clk let go");
	}
	if (voted[1]) {
		prm_command(PRM_CMD_RELEASE_HW_RSC, PARAM_ID_RSC_HW_CORE, &dcodec, 1, "rec: the dcodec vote let go");
	}
	if (voted[0]) {
		prm_command(PRM_CMD_RELEASE_HW_RSC, PARAM_ID_RSC_HW_CORE, &core, 1, "rec: the core vote let go");
	}
}

/* adsp_mic_ios=N: the device made, then the record graph for as long as the mode says (see above) */
static void
mic_ios_thread(__unused void *parameter, __unused wait_result_t result)
{
	int major = cdevsw_add(-1, &rec_cdevsw);
	unsigned recordings = 0, failures = 0;

	rec_ring = kalloc_data(REC_RING_FRAMES * sizeof(int16_t), Z_WAITOK | Z_ZERO);
	if (rec_ring == NULL || major < 0 ||
	    devfs_make_node(makedev(major, 0), DEVFS_CHAR, UID_ROOT, GID_WHEEL, 0666, "hakios-mic") == NULL) {
		tell("adsp: mic: /dev/hakios-mic cannot be made\n");
		rec_ios_runs = false;
		thread_terminate(current_thread());
	}
	tell("adsp: mic: THE MICROPHONE IS IOS'S (/dev/hakios-mic, mode %u): the record graph starts when iOS first records\n",
	    rec_ios_mode);
	rec_ios = true;
	while (!rec_ios_stopping && failures < 3) {
		uint64_t began;

		if (!rec_ios_wants || voice_wanted || voice_active) {
			sleep_ms(20);
			continue;
		}
		recordings++;
		began = now_us();
		tell("adsp: mic: iOS records (%u): the path up\n", recordings);
		rec_in_try = true;
		rec_try(3);
		rec_in_try = false;
		tell("adsp: mic: recording %u ended after %llu ms; %llu frames to the ring, %llu skipped as too late, %llu reads found "
		    "too little\n", recordings, (now_us() - began) / 1000, rec_ring_written, rec_ring_skipped, rec_ring_dry);
		if (rec_ios_stopping) {
			break;
		}
		if (!voice_wanted && (rec_ios_mode != 2 || rec_ios_wants)) {
			/* it ended by itself: not again until iOS has closed the device and opened it again */
			failures++;
			tell("adsp: mic: THE RECORDING BROKE OFF (%u of 3)\n", failures);
			while (rec_ios_wants && !rec_ios_stopping) {
				sleep_ms(20);
			}
		}
	}
	rec_ios_runs = false;
	thread_terminate(current_thread());
}

static void
mic_ios_start(void)
{
	thread_t thread;

	if (!PE_parse_boot_argn("adsp_mic_ios", &rec_ios_mode, sizeof(rec_ios_mode)) || rec_ios_mode == 0) {
		return;
	}
	rec_ios_stopping = false;
	rec_ios_runs = true;
	if (kernel_thread_start(mic_ios_thread, NULL, &thread) != KERN_SUCCESS) {
		rec_ios_runs = false;
		tell("adsp: mic: no thread\n");
		return;
	}
	thread_deallocate(thread);
}

/* before the speakers' path and the DSP go down */
static void
mic_ios_stop(void)
{
	rec_ios_stopping = true;
	for (unsigned ms = 0; ms < 5000 && rec_ios_runs; ms++) {
		sleep_ms(1);
	}
}

/*
 * ---- (12-09 ims11) CALL AUDIO: a call's voice through the audio DSP, as HyperOS sets it up ----
 *
 * HyperOS during an answered VoLTE call (logs/android-ims/gprcap3-1209, rpmsg_trysend kprobe): graph RX (port 0x2012)
 * and TX (0x2013) opened with the GKVs of AHAL_Telephony_QTI's voice call (PAL stream 14, VSID_1, handset + handset mic
 * "triple-mic"), their calibration set, then the voice call proxy manager (VCPM, module instance 4) told the voice
 * session (VSID 0x11c05000), the TDM endpoint (0x4023) and the codec DMA endpoint (0x43af) their formats, RX and TX
 * prepared and started, rx_core_tx_clk asked, and VCPM's session parameters set again (0x08001166: 0, 0, 4). The
 * modem's side of the voice is the DSP's business from there (VCPM <-> the modem's voice services).
 * (12-10 ims12) + the persistent voice calibration (vcal_*: REGISTER_CFG of 20 KB for RX, 17 MB for TX, as HyperOS).
 */
#include "sm8850_adsp_voice.h"

#define VOICE_VSID              0x11c05000u
#define VCPM_IID                4u
#define VOICE_LIST(list, parts) do {                                                                    \
	unsigned n_ = 0;                                                                                \
	bzero(list, sizeof(list));                                                                      \
	list[0] = GPR_APM_IID;                                                                          \
	list[1] = APM_PARAM_ID_SUB_GRAPH_LIST;                                                          \
	for (unsigned p_ = 0; p_ < sizeof(parts) / sizeof(parts[0]); p_++) {                            \
		if (parts[p_].to == 0) {                                                                \
			list[5 + n_++] = parts[p_].subgraph;                                            \
		}                                                                                       \
	}                                                                                               \
	list[4] = n_;                                                                                   \
	list[2] = 4 + 4 * n_;                                                                           \
} while (0)

static volatile bool voice_runs, voice_stopping;

/* one SET_CFG straight to a module's port, in band (as HyperOS's AGM sends these): {iid, pid, size, 0} + data */
static bool
voice_set(uint32_t src_port, uint32_t dest, const uint32_t *params, uint32_t size, const char *what)
{
	uint32_t payload[4 + 64];

	if (size > sizeof(payload) - 16) {
		return false;
	}
	bzero(payload, sizeof(payload));
	payload[3] = size;
	memcpy(payload + 4, params, size);
	if (!gpr_ask(src_port, dest, APM_CMD_SET_CFG, payload, 16 + size, 2000)) {
		tell("adsp: voice: %s: NO ANSWER\n", what);
		return false;
	}
	if (gpr.opcode != GPR_BASIC_RSP_RESULT || gpr.length < 8) {
		tell("adsp: voice: %s: an answer of another kind (opcode %#x)\n", what, gpr.opcode);
		return false;
	}
	tell("adsp: voice: %s: %s (status %#x)\n", what, gpr.words[1] == 0 ? "DONE" : "REFUSED", gpr.words[1]);
	return gpr.words[1] == 0;
}

/* calibration and tags in pieces of whole parameters, at most 1600 bytes each (as rec_try): how many not taken */
static unsigned
voice_cfg(uint32_t src_port, const uint32_t *w, uint32_t total, const char *what)
{
	uint32_t at = 0, bad = 0, pieces = 0;

	while (at < total) {
		uint32_t end = at;

		while (end + 4 <= total) {
			uint32_t words = 4 + ((w[end + 2] + 7) / 8) * 2;

			if (end > at && (end + words - at) * 4 > 1600) {
				break;
			}
			end += words;
		}
		if (end > total || end == at) {
			end = total;
		}
		bad += !graph_command(src_port, APM_CMD_SET_CFG, what, w + at, (end - at) * 4);
		pieces++;
		at = end;
	}
	tell("adsp: voice: %s: %u pieces, %u not taken\n", what, pieces, bad);
	return bad;
}

/* VCPM's session parameter (0x0800116b) as HyperOS sets it, with 0x08001166 = state */
static void
voice_session(uint32_t src_port, uint32_t state)
{
	const uint32_t p[] = { VCPM_IID, 0x0800116bu, 0x28, 0, VOICE_VSID, 4, 0x08001166u, state, 0x080011b6u, 0,
		0x08001167u, 0, 0x0800116du, 1 };

	voice_set(src_port, VCPM_IID, p, sizeof(p), state ? "VCPM session (0x8001166 = 4)" : "VCPM session (0x8001166 = 0)");
}

/*
 * ---- (12-10 ims12) the PERSISTENT voice calibration, as HyperOS registers it during a call ----
 *
 * HyperOS (gprcap3-1209): after RX's SET_CFG, a SHARED_MEM_MAP (pool 3, offset mode) and three APM_CMD_REGISTER_CFG
 * (subgraphs b0000044/41/40: 0x4af0, 0x3c8, 0x418 bytes); after TX's, two (b000003f 0xef0, b00000b1 0x108ae18 = with
 * Xiaomi's AI noise-suppression models). These are the VCPM blobs GSL builds from the ACDB (AcdbGetSupbgraphCalPersist ->
 * BuildVcpmBlob): the voice modules' calibration lives ONLY there. work/acdb/vcpmblob.py builds them offline (sizes =
 * HyperOS's), vcpmpack.py packs them into voice-cal.bin (header page + 4 KB-aligned buffers), carried by the flashboot
 * image (under /private/preboot once the storage system is the root). Read once per boot, kept; mapped through touch's
 * SMMU bank for stream 0x1001 (the APM's, as the speakers') only while a call runs.
 */
#define APM_CMD_REGISTER_CFG    0x01001008u
#define APM_CMD_DEREGISTER_CFG  0x01001009u
#define VCAL_PATH               "/private/preboot/voice/voice-cal.bin"
#define VCAL_IOVA               0x30000000ull   /* 2 MB slots 0x180.. of touch's bank (radio ends at 0x30000000, camera from 0x3c000000) */
#define VCAL_DSP_ADDRESS        (VCAL_IOVA | 1ull << 32)
#define VCAL_STREAM             0x1001u
#define VCAL_MAX_BYTES          (48u << 20)
#define VCAL_MAX                8u

static struct { uint32_t graph, sg, offset, size; } vcal_entry[VCAL_MAX];
static bool vcal_registered[VCAL_MAX];
static uint32_t vcal_count, vcal_bytes, vcal_slots, vcal_handle, vcal_group = ~0u, vcal_bank;
static vm_offset_t vcal_mem, vcal_l3, vcal_smmu;
static bool vcal_loaded, vcal_tried, vcal_shared, vcal_own_group;

static bool
vcal_load(void)
{
	vfs_context_t context = vfs_context_kernel();
	vnode_t vnode = NULLVP;
	struct vnode_attr attributes;
	uint32_t head[4 + 4 * VCAL_MAX], on = 1;
	uint64_t *l3;
	int left = 0, error;

	PE_parse_boot_argn("voice_cal", &on, sizeof(on));
	if (on == 0) {
		tell("adsp: voice: cal: voice_cal=0: without the persistent calibration\n");
		return false;
	}
	if (vcal_tried) {
		return vcal_loaded;
	}
	vcal_tried = true;
	if (rootvnode == NULLVP || vnode_lookup(VCAL_PATH, 0, &vnode, context) != 0) {
		tell("adsp: voice: cal: no %s (a flashboot image without it): the call goes on WITHOUT the persistent calibration\n",
		    VCAL_PATH);
		return false;
	}
	bzero(head, sizeof(head));
	VATTR_INIT(&attributes);
	VATTR_WANTED(&attributes, va_data_size);
	error = vnode_getattr(vnode, &attributes, context);
	if (error == 0) {
		error = vn_rdwr(UIO_READ, vnode, (caddr_t)head, (int)sizeof(head), 0, UIO_SYSSPACE, 0, vfs_context_ucred(context),
		    &left, vfs_context_proc(context));
	}
	if (error != 0 || left != 0 || head[0] != 0x4c414356u || head[1] != 1 || head[2] == 0 || head[2] > VCAL_MAX ||
	    head[3] == 0 || head[3] > VCAL_MAX_BYTES || (head[3] & 0xfff) != 0 || attributes.va_data_size != 4096ull + head[3]) {
		tell("adsp: voice: cal: %s is not a voice-cal file (error %d, magic %#x, version %u, %u buffers, %u bytes, file %llu)\n",
		    VCAL_PATH, error, head[0], head[1], head[2], head[3], (unsigned long long)attributes.va_data_size);
		vnode_put(vnode);
		return false;
	}
	vcal_count = head[2];
	vcal_bytes = head[3];
	for (uint32_t i = 0; i < vcal_count; i++) {
		const uint32_t *e = head + 4 + 4 * i;

		vcal_entry[i].graph = e[0];
		vcal_entry[i].sg = e[1];
		vcal_entry[i].offset = e[2];
		vcal_entry[i].size = e[3];
		if (e[0] > 1 || (e[2] & 0xfff) != 0 || e[3] <= 8 || e[2] >= vcal_bytes || e[3] > vcal_bytes - e[2]) {
			tell("adsp: voice: cal: buffer %u bad (graph %u, offset %#x, %u bytes)\n", i, e[0], e[2], e[3]);
			vnode_put(vnode);
			return false;
		}
	}
	vcal_slots = (vcal_bytes + 0x1fffffu) >> 21;
	if (kmem_alloc(kernel_map, &vcal_mem, vcal_bytes, KMA_KOBJECT | KMA_DATA, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		vcal_mem = 0;
		tell("adsp: voice: cal: no %u KB of memory\n", vcal_bytes >> 10);
		vnode_put(vnode);
		return false;
	}
	if (kmem_alloc(kernel_map, &vcal_l3, 4096u * vcal_slots, KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) !=
	    KERN_SUCCESS) {
		vcal_l3 = 0;
		kmem_free(kernel_map, vcal_mem, vcal_bytes);
		vcal_mem = 0;
		tell("adsp: voice: cal: no memory for the tables\n");
		vnode_put(vnode);
		return false;
	}
	left = 0;
	error = vn_rdwr(UIO_READ, vnode, (caddr_t)vcal_mem, (int)vcal_bytes, 4096, UIO_SYSSPACE, 0, vfs_context_ucred(context),
	    &left, vfs_context_proc(context));
	vnode_put(vnode);
	if (error != 0 || left != 0) {
		tell("adsp: voice: cal: read error %d, %d bytes left\n", error, left);
		kmem_free(kernel_map, vcal_l3, 4096u * vcal_slots);
		kmem_free(kernel_map, vcal_mem, vcal_bytes);
		vcal_l3 = vcal_mem = 0;
		return false;
	}
	l3 = (uint64_t *)vcal_l3;
	for (uint32_t off = 0; off < vcal_bytes; off += 0x1000) {
		/* as the speakers' (play_smmu_on): page, attribute 0, read/write, inner shareable, access flag; one table per 2 MB */
		l3[off >> 12] = kvtophys(vcal_mem + off) | 3 | 1u << 6 | 3u << 8 | 1u << 10;
	}
	flush_dcache64((addr64_t)vcal_mem, vcal_bytes, FALSE);
	flush_dcache64((addr64_t)vcal_l3, 4096u * vcal_slots, FALSE);
	settle();
	vcal_loaded = true;
	tell("adsp: voice: cal: %s: %u buffers, %u KB, %u SMMU slots of 2 MB\n", VCAL_PATH, vcal_count, vcal_bytes >> 10, vcal_slots);
	return true;
}

static void
vcal_smmu_off(void)
{
	uint32_t bank;

	if (vcal_group != ~0u && vcal_own_group) {
		wr(vcal_smmu + 0x800 + 4 * vcal_group, 0);
		wr(vcal_smmu + 0xc00 + 4 * vcal_group, 2u << 16);         /* back to "fault", as found */
	}
	vcal_group = ~0u;
	if (vcal_shared) {
		for (uint32_t s = 0; s < vcal_slots; s++) {
			(void)hakios_touch_smmu_share(VCAL_IOVA + ((uint64_t)s << 21), 0, &bank);
		}
		vcal_shared = false;
	}
}

/* the memory to the DSP: SMMU (touch's bank, stream 0x1001), then on the APM; true with vcal_handle */
static bool
vcal_map(uint32_t port)
{
	uint32_t groups, s2cr;

	if (!vcal_load()) {
		return false;
	}
	for (uint32_t s = 0; s < vcal_slots; s++) {
		if (!hakios_touch_smmu_share(VCAL_IOVA + ((uint64_t)s << 21), kvtophys(vcal_l3 + 4096u * s), &vcal_bank)) {
			tell("adsp: voice: cal: SMMU slot %u not given (touch's bank not up?): without the calibration\n", s);
			while (s-- > 0) {
				(void)hakios_touch_smmu_share(VCAL_IOVA + ((uint64_t)s << 21), 0, &vcal_bank);
			}
			return false;
		}
	}
	vcal_shared = true;
	if (vcal_smmu == 0) {
		vcal_smmu = ml_io_map(PLAY_SMMU_PHYS, 0x2000);
	}
	groups = rd(vcal_smmu + 0x20) & 0xff;
	vcal_group = play_smmu_group(vcal_smmu, groups, VCAL_STREAM, groups);
	if (vcal_group == groups) {
		tell("adsp: voice: cal: the SMMU has no free match group\n");
		vcal_group = ~0u;
		vcal_smmu_off();
		return false;
	}
	{
		uint32_t smr = rd(vcal_smmu + 0x800 + 4 * vcal_group);

		vcal_own_group = !((smr >> 31) && (smr & 0xffff) == VCAL_STREAM);
	}
	if (vcal_own_group) {
		wr(vcal_smmu + 0xc00 + 4 * vcal_group, vcal_bank);
		wr(vcal_smmu + 0x800 + 4 * vcal_group, 1u << 31 | 0x80u << 16 | VCAL_STREAM);
	} else if (((s2cr = rd(vcal_smmu + 0xc00 + 4 * vcal_group)) & 0xff) != vcal_bank || ((s2cr >> 16) & 3) != 0) {
		tell("adsp: voice: cal: stream %#x already goes elsewhere (S2CR %#x, touch's bank %u): without the calibration\n",
		    VCAL_STREAM, s2cr, vcal_bank);
		vcal_group = ~0u;
		vcal_smmu_off();
		return false;
	}
	{
		uint32_t map[5] = { 3u | 1u << 16, 4u, (uint32_t)VCAL_DSP_ADDRESS, (uint32_t)(VCAL_DSP_ADDRESS >> 32), vcal_bytes };

		if (!gpr_ask(port, GPR_APM_IID, APM_CMD_SHARED_MEM_MAP_REGIONS, map, sizeof(map), 2000) ||
		    gpr.opcode != APM_CMD_RSP_SHARED_MEM_MAP_REGIONS || gpr.length < 4) {
			tell("adsp: voice: cal: the memory NOT MAPPED on the APM (answer %#x, %u bytes: %#x %#x)\n", gpr.opcode, gpr.length,
			    gpr.words[0], gpr.words[1]);
			vcal_smmu_off();
			return false;
		}
		vcal_handle = gpr.words[0];
	}
	tell("adsp: voice: cal: %u KB mapped (SMMU group %u%s, bank %u, the DSP's %#llx): APM handle %#x\n", vcal_bytes >> 10,
	    vcal_group, vcal_own_group ? "" : " shared with the speakers'", vcal_bank, VCAL_DSP_ADDRESS, vcal_handle);
	return true;
}

/* REGISTER_CFG (or DEREGISTER_CFG) of one graph's buffers (graph 0 RX, 1 TX), from that graph's port: how many done */
static unsigned
vcal_register(uint32_t port, uint32_t graph, uint32_t opcode)
{
	unsigned done = 0;

	for (uint32_t i = 0; i < vcal_count; i++) {
		uint32_t p[4];
		bool answered, ok;

		if (vcal_entry[i].graph != graph || (opcode == APM_CMD_DEREGISTER_CFG && !vcal_registered[i])) {
			continue;
		}
		p[0] = vcal_entry[i].offset + 8;        /* (the 8-byte AcdbSgIdPersistData header skipped, as GSL) */
		p[1] = 0;
		p[2] = vcal_handle;
		p[3] = vcal_entry[i].size - 8;
		answered = gpr_ask(port, GPR_APM_IID, opcode, p, sizeof(p), 5000) && gpr.opcode == GPR_BASIC_RSP_RESULT &&
		    gpr.length >= 8 && gpr.words[0] == opcode;
		ok = answered && gpr.words[1] == 0;
		tell("adsp: voice: cal: %s %s subgraph %#x (%#x bytes): %s (status %#x)\n",
		    opcode == APM_CMD_REGISTER_CFG ? "REGISTER" : "deregister", graph ? "TX" : "RX", vcal_entry[i].sg, p[3],
		    !answered ? "NO ANSWER" : ok ? "DONE" : "REFUSED", answered ? gpr.words[1] : 0);
		vcal_registered[i] = opcode == APM_CMD_REGISTER_CFG && ok;
		done += ok;
	}
	return done;
}

static void
vcal_unmap(uint32_t port)
{
	if (vcal_handle != 0) {
		uint32_t h = vcal_handle;
		bool answered = gpr_ask(port, GPR_APM_IID, APM_CMD_SHARED_MEM_UNMAP_REGIONS, &h, sizeof(h), 2000);

		tell("adsp: voice: cal: unmapped on the APM: %s (answer %#x, status %#x)\n", answered ? "answered" : "NO ANSWER",
		    answered ? gpr.opcode : 0, answered && gpr.length >= 8 ? gpr.words[1] : 0);
		vcal_handle = 0;
	}
	vcal_smmu_off();
}

/* (rec_try in voice mode, the mic hardware up) the call's graphs up; kept while the call wants audio; then down */
static void
voice_graphs(uint32_t src_port)
{
	uint32_t rx_list[5 + 16 + 1], tx_list[5 + 16 + 1], rx_size, tx_size, rx = src_port, tx = src_port + 1;
	uint32_t gain = 13, volume = 0, old_pins[4], seq = 1;   /* (12-10 ims13: 0 dB as HyperOS's call; was 48 = -6 dB) */
	bool tdm = false, rx_open = false, tx_open = false, rx_started = false, tx_started = false, amps = false;
	bool rxtx_clock = false, vcal_up = false;
	static vm_offset_t tlmm;
	uint64_t began = now_us();

	PE_parse_boot_argn("voice_gain", &gain, sizeof(gain));
	PE_parse_boot_argn("voice_vol", &volume, sizeof(volume));
	PE_parse_boot_argn("adsp_mic_seq", &seq, sizeof(seq));
	VOICE_LIST(rx_list, adsp_vrx_graph_parts);
	VOICE_LIST(tx_list, adsp_vtx_graph_parts);
	rx_size = (16 + rx_list[2] + 7) & ~7u;
	tx_size = (16 + tx_list[2] + 7) & ~7u;
	tell("adsp: voice: A CALL: its graphs up (RX %u subgraphs, TX %u; ports %#x / %#x)\n", rx_list[4], tx_list[4], rx, tx);

	if (tlmm == 0) {
		tlmm = ml_io_map(PLAY_TLMM_PHYS, 0x100000);
	}
	for (unsigned i = 0; i < 4; i++) {
		old_pins[i] = rd(tlmm + 0x1000UL * play_pins[i]);
		wr(tlmm + 0x1000UL * play_pins[i], 1u << 2 | 3u << 6);  /* function 1, 8 mA, no pull (as play_up) */
	}
	{
		uint32_t words[5] = { 1, CLOCK_PRI_TDM_IBIT, TDM_BIT_CLOCK, 4, 0 };

		tdm = prm_command(PRM_CMD_REQUEST_HW_RSC, PARAM_ID_RSC_AUDIO_HW_CLK, words, 5, "voice: the primary TDM bit clock");
	}
	amps = hakios_cs35l43_prepare(MIN(gain, 20u));
	bool on_speaker = voice_speaker;
	hakios_cs35l43_earpiece(!on_speaker);

	if (!(rx_open = graph_command(rx, APM_CMD_GRAPH_OPEN, "voice: RX open", adsp_vrx_graph_open, sizeof(adsp_vrx_graph_open)))) {
		goto down;
	}
	voice_cfg(rx, adsp_vrx_graph_cfg, sizeof(adsp_vrx_graph_cfg) / 4, "voice: RX calibration and tags");
	if ((vcal_up = vcal_map(rx))) {
		vcal_register(rx, 0, APM_CMD_REGISTER_CFG);     /* (12-10 ims12: HyperOS's order: after RX's SET_CFG) */
	}
	if (!(tx_open = graph_command(tx, APM_CMD_GRAPH_OPEN, "voice: TX open", adsp_vtx_graph_open, sizeof(adsp_vtx_graph_open)))) {
		goto down;
	}
	voice_cfg(tx, adsp_vtx_graph_cfg, sizeof(adsp_vtx_graph_cfg) / 4, "voice: TX calibration and tags");
	if (vcal_up) {
		vcal_register(tx, 1, APM_CMD_REGISTER_CFG);
	}
	{
		const uint32_t p[] = { VCPM_IID, 0x080011bcu, 4, 0, VOICE_VSID, 0 };

		voice_set(rx, VCPM_IID, p, sizeof(p), "VCPM 0x80011bc (VSID) from RX");
	}
	{
		const uint32_t p[] = { VCPM_IID, 0x08001310u, 8, 0, VOICE_VSID, 3 };

		voice_set(tx, VCPM_IID, p, sizeof(p), "VCPM 0x8001310 from TX");
	}
	{
		const uint32_t p[] = { VCPM_IID, 0x080011bcu, 4, 0, VOICE_VSID, 0,
			0x465b, 0x08001024u, 12, 0, 48000, 0x00020020, 0x00020001, 0,
			0x41dd, 0x08001024u, 12, 0, 48000, 0x00020020, 0x00020001, 0 };

		voice_set(rx, GPR_APM_IID, p, sizeof(p), "VCPM + the RX MFCs' output (through the APM)");
	}
	voice_session(rx, 0);
	{
		const uint32_t mf[] = { 0x4023, 0x08001017u, 12, 0, 48000, 0x00030020, 1, 0 };
		const uint32_t intf[] = { 0x4023, 0x0800101bu, 0x1c, 0, 0, 0, 0x00010001, 7, 0x00200004, 1, 1, 0 };

		voice_set(rx, 0x4023, mf, sizeof(mf), "RX TDM endpoint 48 kHz 32 bits 3 channels");
		voice_set(rx, 0x4023, intf, sizeof(intf), "RX TDM interface (slots 0-2)");
	}
	if (!graph_command(rx, APM_CMD_GRAPH_PREPARE, "voice: RX prepare", rx_list, rx_size) ||
	    !(rx_started = graph_command(rx, APM_CMD_GRAPH_START, "voice: RX start", rx_list, rx_size))) {
		goto down;
	}
	{
		const uint32_t mf[] = { 0x43af, 0x08001017u, 12, 0, 48000, 0x00030010, 1, 0 };
		const uint32_t intf[] = { 0x43af, 0x08001063u, 12, 0, 1, 4, 0xe, 0 };

		voice_set(tx, 0x43af, mf, sizeof(mf), "TX codec DMA endpoint 48 kHz 16 bits 3 channels");
		voice_set(tx, 0x43af, intf, sizeof(intf), "TX codec DMA interface (RXTX TX3, mics 0xe)");
	}
	if (!graph_command(tx, APM_CMD_GRAPH_PREPARE, "voice: TX prepare", tx_list, tx_size) ||
	    !(tx_started = graph_command(tx, APM_CMD_GRAPH_START, "voice: TX start", tx_list, tx_size))) {
		goto down;
	}
	if (seq) {
		uint64_t base = now_us();
		unsigned bad = 0;

		for (size_t i = 0; i < sizeof(mic_seq_post) / sizeof(mic_seq_post[0]); i++) {
			while (now_us() - base < (uint64_t)mic_seq_post[i].t * 100) {
				sleep_us(100);
			}
			bad += !mic_seq_write(mic_seq_post[i].dev, mic_seq_post[i].reg, mic_seq_post[i].val);
		}
		tell("adsp: voice: HyperOS's mic writes after START replayed (%u failed)\n", bad);
	}
	{
		uint32_t c[5] = { 1, 0x312, CODEC_MCLK, 1, 0 };

		rxtx_clock = prm_command(PRM_CMD_REQUEST_HW_RSC, PARAM_ID_RSC_AUDIO_HW_CLK, c, 5, "voice: rx_core_tx_clk (0x312)");
	}
	voice_session(rx, 0);
	voice_session(rx, 0);
	voice_session(rx, 4);
	if (amps) {
		amps = hakios_cs35l43_start_only(-(int32_t)MIN(volume, 800u), 1);
		if (amps && on_speaker) {
			hakios_cs35l43_speakerphone(true, -(int32_t)MIN(volume, 800u), MIN(gain, 20u));
		}
	}
	tell("adsp: voice: THE CALL'S AUDIO IS UP after %llu ms: the earpiece (top amplifier %s, gain %u dB, %u/8 dB under 0), "
	    "mics 1-3\n", (now_us() - began) / 1000, amps ? "ON" : "NOT ON", gain, volume);
	while (voice_wanted && !rec_ios_stopping && !voice_stopping) {
		if (voice_speaker != on_speaker) {
			/*
			 * (sip9) iOS's speaker button: GPIO 174 sends the top amplifier's output to the loudspeaker (HIGH) or the
			 * earpiece (LOW); the graphs and their (handset) calibration stay as they are. First version: HyperOS's
			 * speakerphone path (bottom amplifier, speaker calibration) not yet captured.
			 */
			on_speaker = voice_speaker;
			/* (calls1c) as HyperOS's speakerphone: + top gain 18 dB + the bottom amplifier (cs35l43.c) */
			if (amps) {
				hakios_cs35l43_speakerphone(on_speaker, -(int32_t)MIN(volume, 800u), MIN(gain, 20u));
			} else {
				hakios_cs35l43_earpiece(!on_speaker);
			}
			tell("adsp: voice: the call's sound is now on the %s\n", on_speaker ? "LOUDSPEAKER (top + bottom)" : "earpiece");
		}
		sleep_ms(20);
	}
down:
	if (amps && on_speaker) {
		hakios_cs35l43_speakerphone(false, 0, MIN(gain, 20u));   /* (the bottom amplifier back on its own slot) */
	}
	hakios_cs35l43_stop();
	hakios_cs35l43_earpiece(false);
	if (tx_started) {
		graph_command(tx, APM_CMD_GRAPH_STOP, "voice: TX stop", tx_list, tx_size);
	}
	if (vcal_up) {
		vcal_register(tx, 1, APM_CMD_DEREGISTER_CFG);   /* (before the close, as GSL's graph close) */
	}
	if (tx_open) {
		graph_command(tx, APM_CMD_GRAPH_CLOSE, "voice: TX close", tx_list, tx_size);
	}
	if (rx_started) {
		graph_command(rx, APM_CMD_GRAPH_STOP, "voice: RX stop", rx_list, rx_size);
	}
	if (vcal_up) {
		vcal_register(rx, 0, APM_CMD_DEREGISTER_CFG);
	}
	if (rx_open) {
		graph_command(rx, APM_CMD_GRAPH_CLOSE, "voice: RX close", rx_list, rx_size);
	}
	if (vcal_up) {
		vcal_unmap(rx);
	}
	if (rxtx_clock) {
		prm_command(PRM_CMD_RELEASE_HW_RSC, PARAM_ID_RSC_AUDIO_HW_CLK, (const uint32_t[2]){ 1, 0x312 }, 2, "voice: rx_core_tx_clk let go");
	}
	if (tdm) {
		prm_command(PRM_CMD_RELEASE_HW_RSC, PARAM_ID_RSC_AUDIO_HW_CLK, (const uint32_t[2]){ 1, CLOCK_PRI_TDM_IBIT }, 2,
		    "voice: the TDM bit clock let go");
	}
	for (unsigned i = 0; i < 4; i++) {
		wr(tlmm + 0x1000UL * play_pins[i], old_pins[i]);
	}
	tell("adsp: voice: the call's graphs are down (%llu ms after they began)\n", (now_us() - began) / 1000);
}

static void
voice_thread(__unused void *parameter, __unused wait_result_t result)
{
	tell("adsp: voice: READY: a call's audio comes up when mpss says a call has one (earpiece + mics)\n");
	while (!voice_stopping) {
		if (!voice_wanted) {
			sleep_ms(20);
			continue;
		}
		voice_active = true;
		tell("adsp: voice: a call wants audio: iOS's speakers' path stopped, its mic held\n");
		spk_stop();
		for (unsigned ms = 0; ms < 3000 && rec_in_try; ms++) {
			sleep_ms(1);
		}
		rec_voice = true;
		rec_try(5);
		rec_voice = false;
		voice_active = false;
		spk_start();
		tell("adsp: voice: the call's audio is over: iOS's speakers' path back\n");
		while (voice_wanted && !voice_stopping) {
			sleep_ms(50);   /* (the graphs ended by themselves: not again for this call) */
		}
	}
	voice_runs = false;
	thread_terminate(current_thread());
}

static void
voice_start(void)
{
	thread_t thread;
	uint32_t on = 1;

	PE_parse_boot_argn("voice_audio", &on, sizeof(on));
	if (on == 0) {
		return;
	}
	voice_stopping = false;
	voice_runs = true;
	if (kernel_thread_start(voice_thread, NULL, &thread) != KERN_SUCCESS) {
		voice_runs = false;
		tell("adsp: voice: no thread\n");
		return;
	}
	thread_deallocate(thread);
}

static void
voice_stop(void)
{
	voice_stopping = true;
	for (unsigned ms = 0; ms < 5000 && voice_runs; ms++) {
		sleep_ms(1);
	}
}

/* (mpss.c, from every call list the modem sends) whether a call has audio now: never blocks */
void hakios_adsp_voice(bool on);
void
hakios_adsp_voice(bool on)
{
	if (on != voice_wanted) {
		tell("adsp: voice: mpss: a call %s audio\n", on ? "HAS" : "no longer has");
	}
	voice_wanted = on;
	if (!on) {
		voice_speaker = false;          /* (sip9) every call begins on the earpiece, as iOS's own */
	}
}

/* (2026-12-11 sip9, mpss.c "S 0/1" from libhakios-calls: iOS's speaker button) the call's sound on the loudspeaker or not */
void hakios_adsp_voice_speaker(bool on);
void
hakios_adsp_voice_speaker(bool on)
{
	tell("adsp: voice: iOS wants the %s\n", on ? "LOUDSPEAKER" : "earpiece");
	voice_speaker = on;
}

static bool
step_gpr(void)
{
	uint32_t apm_header[4] = { 0, 0, 0, 0 }, state = 0, asked = 0, wait_seconds = 10;
	uint64_t began = now_us();

	PE_parse_boot_argn("adsp_apr_wait", &wait_seconds, sizeof(wait_seconds));
	announce("ask AudioReach's APM over GPR (the channel adsp_apps) whether the audio framework is up (APM_CMD_GET_SPF_STATE)");
	if (!glink.channel[CHANNEL_GPR].open) {
		printf("adsp: %u: the channel \"adsp_apps\" is not open\n", step);
		return false;
	}
	/* first: are the DSP's protection domains up, the audio one (where the APM runs) above all? */
	{
		static const char *const domains[] = { "msm/adsp/root_pd", "msm/adsp/audio_pd" };

		for (unsigned d = 0; d < sizeof(domains) / sizeof(domains[0]); d++) {
			uint32_t domain_state = 0;

			if (servreg_state(domains[d], &domain_state)) {
				printf("adsp: %u: THE DOMAIN \"%s\" IS %s (%#x)\n", step, domains[d], domain_state == 0x1fffffff ? "UP" :
				    domain_state == 0x0fffffff ? "DOWN" : domain_state == 0x7fffffff ? "NOT YET KNOWN" : "in another state",
				    domain_state);
			}
		}
	}
	/*
	 * The question as Qualcomm's own audio kernel (spf-core) asks it, the default: the header alone, from spf_core's
	 * port (the tree's spf_core reg = <3>); adsp_gpr_src=N another port, adsp_gpr_cmdhdr=1 with mainline's APM
	 * command header (q6apm.c), which the DSP left unanswered (2026-10-31, 14 times from port 1)
	 */
	uint32_t src_port = 3, with_header = 0;

	PE_parse_boot_argn("adsp_gpr_src", &src_port, sizeof(src_port));
	PE_parse_boot_argn("adsp_gpr_cmdhdr", &with_header, sizeof(with_header));
	printf("adsp: %u: from port %u, %s\n", step, src_port, with_header ? "with an APM command header" : "the header alone");
	while (now_us() - began < wait_seconds * 1000000ull) {
		asked++;
		if (gpr_ask(src_port, GPR_APM_IID, APM_CMD_GET_SPF_STATE, apm_header, with_header ? sizeof(apm_header) : 0, 500) &&
		    gpr.opcode == APM_CMD_RSP_GET_SPF_STATE) {
			state = gpr.words[0];
			if (state == 1) {
				break;
			}
		}
		sleep_ms(200);
	}
	audio_up = state == 1;
	printf("adsp: %u: %s after %llu ms and %u questions (the last answer: opcode %#x, %u bytes, %#x); GPR in %u, out %u\n", step,
	    state == 1 ? "THE AUDIO FRAMEWORK (AudioReach, SPF) IS UP" : "THE AUDIO FRAMEWORK DOES NOT SAY IT IS UP",
	    (now_us() - began) / 1000, asked, gpr.opcode, gpr.length, gpr.length >= 4 ? gpr.words[0] : 0, gpr.in, gpr.out);
	if (audio_up && option("adsp_graph")) {
		graph_try(src_port);
	}
	if (audio_up && option("adsp_play")) {
		graph_play(src_port);
	}
	if (audio_up && option("adsp_mic")) {
		mic_look();
	}
	if (audio_up && option("adsp_rec")) {
		rec_try(src_port);
	}
	return audio_up;
}

/* ---- step 11: APR ---------------------------------------------------------------------------------- */

static bool
step_apr(void)
{
	uint32_t wait_seconds = 10, asked = 0, state = 0;
	uint64_t began = now_us();

	if (popsicle) {
		return step_gpr();
	}
	PE_parse_boot_argn("adsp_apr_wait", &wait_seconds, sizeof(wait_seconds));
	announce("ask the audio DSP's core service over APR whether the audio services are up (again and again, as Android "
	    "does), then which services it has");
	for (unsigned ms = 0; ms < 3000 && !glink.channel[CHANNEL_APR].open; ms++) {
		sleep_ms(1);
	}
	if (!glink.channel[CHANNEL_APR].open) {
		printf("adsp: %u: the channel \"apr_audio_svc\" is not open: the DSP has not opened it\n", step);
		return false;
	}
	while (now_us() - began < wait_seconds * 1000000ull) {
		asked++;
		if (apr_ask(APR_SVC_ADSP_CORE, AVCS_CMD_ADSP_EVENT_GET_STATE, NULL, 0, 500) &&
		    apr_answer.opcode == AVCS_CMDRSP_ADSP_EVENT_GET_STATE) {
			state = apr_answer.words[0];
			if (state == 1) {
				break;
			}
		}
		sleep_ms(200);
	}
	audio_up = state == 1;
	printf("adsp: %u: %s after %llu ms and %u questions (the last answer: opcode %#x, %u bytes, %#x)\n", step, state == 1 ?
	    "THE AUDIO SERVICES ARE UP" : "THE AUDIO SERVICES DO NOT SAY THEY ARE UP", (now_us() - began) / 1000, asked,
	    apr_answer.opcode, apr_answer.length, apr_answer.words[0]);
	if (apr_ask(APR_SVC_ADSP_CORE, AVCS_GET_VERSIONS, NULL, 0, 1000)) {
		char line[400];
		int at = 0;

		for (uint32_t i = 0; i < apr_answer.length / 4 && i < 64 && at < (int)sizeof(line) - 12; i++) {
			at += snprintf(line + at, sizeof(line) - (size_t)at, " %#x", apr_answer.words[i]);
		}
		printf("adsp: %u: the services and their versions (opcode %#x, %u bytes):%s\n", step, apr_answer.opcode,
		    apr_answer.length, line);
	} else {
		printf("adsp: %u: no answer to the question of the services' versions\n", step);
	}
	return state == 1;
}

/* ---- the steps, and their end ----------------------------------------------------------------------- */

static bool (*const steps[STEPS])(void) = {
	step_survey, step_firmware, step_mailbox, step_header, step_image, step_our_item, step_start, step_queues, step_link,
	step_qrtr, step_apr,
};

static bool keep;                       /* the DSP and the link stay up while the system runs (adsp_keep, adsp=1) */

static void
steps_over(uint32_t done)
{
	lck_mtx_lock(&dsp_lock);
	if (dsp_started && done == last_step && keep) {
		printf("adsp: THE AUDIO DSP STAYS ON while the system runs%s\n", link_runs ? ", and the link with it" : "");
	} else if (dsp_started) {
		dsp_shutdown("the steps are over");
	}
	lck_mtx_unlock(&dsp_lock);
}

/* When the run ends in order: a DSP that runs is shut down, for the next kernel to start again. */
void
hakios_sm8850_adsp_stop(void)
{
	battmgr_stop();
	voice_stop();                          /* (12-09 ims11: a call's audio) */
	mic_ios_stop();                        /* (popsicle's microphone for iOS, adsp_mic_ios=N) */
	spk_stop();                            /* (popsicle's speakers' path, spk=1: the same) */
	hakios_sound_dsp_down();               /* the amplifiers, the stream and the port first, while the DSP still listens */
	hakios_mic_dsp_down();                 /* and what the microphones' path has asked for */
	lck_mtx_lock(&dsp_lock);
	if (dsp_started) {
		unsigned services = 0;
		uint32_t node = qrtr_peer;
		bool down;

		for (unsigned i = 0; i < sizeof(qrtr_servers) / sizeof(qrtr_servers[0]); i++) {
			services += qrtr_servers[i].there;
		}
		down = dsp_shutdown("the run is about to end");
		/* (said again at the end: a long run's log keeps its beginning and its end, and the middle may be gone) */
		tell("adsp: the audio DSP is off: it had been up%s (node %u, %u services; audio services %s), it %s, and TrustZone %s\n",
		    node ? " and linked" : ", NOT LINKED", node, services, audio_up ? "up" : "NOT UP", stopped_by_its_word ?
		    "stopped when asked" : "DID NOT SAY IT HAD STOPPED", down ? "has shut it down" : "DID NOT SHUT IT DOWN");
	}
	lck_mtx_unlock(&dsp_lock);
}

/* The same on a panic's way back to the loader: one processor, interrupts off, no lock, no sleep. */
void
hakios_sm8850_adsp_quiesce(void)
{
	hakios_sound_quiesce();                /* the amplifiers off, whatever the DSP's state */
	hakios_cs35l43_quiesce();              /* (popsicle's, if adsp_play=2 had them on) */
	if (!dsp_started) {
		return;
	}
	leaving = true;
	new_from = ~0u;
	dsp_shutdown("the kernel is on its way back to the loader");
}

static void
run_steps(void)
{
	uint32_t done = 0;

	for (step = 1; step <= last_step; step++) {
		if (!steps[step - 1]()) {
			printf("adsp: step %u: FAILED; the steps after it are not attempted\n", step);
			break;
		}
		printf("adsp: step %u: done\n", step);
		done = step;
	}
	step = done;
	new_from = STEPS + 1;
	steps_over(done);
	tell("adsp: over after step %u; %s\n", done, last_write);
}

/* (2026-12-02) frpc=1: FastRPC to the sensors PD and its file service -- board/fastrpc_sm8850.h */
#include "fastrpc_sm8850.h"

static void
whole_thread(__unused void *parameter, __unused wait_result_t result)
{
	uint64_t began = now_us();
	unsigned services = 0;

	if (mpss_starting) {            /* (12377) not beside the modem's TrustZone calls */
		for (unsigned waited = 0; !mpss_tz_over && waited < 60000; waited += 50) {
			delay_for_interval(50, NSEC_PER_MSEC);
		}
		printf("adsp: the modem's TrustZone work is %s: the audio DSP now\n", mpss_tz_over ? "over" : "NOT over after 60 s");
		began = now_us();
	}

	/* (the firmware may be on the root file system, which is not mounted yet when this begins: a minute at most) */
	for (unsigned waited = 0; waited < 300 && rootvnode == NULLVP; waited++) {
		sleep_ms(200);
	}
	wait_for_fw("adsp.mdt");       /* (popsicle 2026-11-27) root_apfs=: not on the boot image */
	run_steps();
	for (unsigned i = 0; i < sizeof(qrtr_servers) / sizeof(qrtr_servers[0]); i++) {
		services += qrtr_servers[i].there;
	}
	if (step == STEPS && dsp_started) {
		tell("adsp: THE AUDIO DSP IS UP AND LINKED, its audio services up (APR), %llu ms after the kernel began on it (the "
		    "root's waited for included): node %u, %u services; it stays on\n", (now_us() - began) / 1000, qrtr_peer, services);
		hakios_sound_dsp_up();         /* (boot-arg sound=N: the speakers' path, hakios.sound.c) */
		if (popsicle) {
			spk_start();            /* (boot-arg spk=1: popsicle's speakers, for what iOS plays) */
			mic_ios_start();        /* (boot-arg adsp_mic_ios=N: popsicle's microphone, for what iOS records) */
			voice_start();          /* (12-09 ims11, boot-arg voice_audio=1 default: a call's audio) */
		}
		hakios_mic_dsp_up();           /* (boot-arg mic=N: the microphones' path, hakios.mic.c) */
		battmgr_start();                /* (how the battery is, from the DSP; battmgr=0: not asked) */
		if (popsicle) {
			frpc_start();           /* (boot-arg frpc=1: the sensors PD's files, board/fastrpc_sm8850.h) */
			ssc_start();            /* (boot-arg ssc=N: the sensor hub, board/ssc_sm8850.h) */
		}
	} else {
		tell("adsp: THE AUDIO DSP DID NOT COME UP: step %u failed (%s); see the kernel's own log for the steps\n", step + 1,
		    last_write);
	}
	thread_terminate(current_thread());
}

/* ---- mpss=1 (popsicle): the modem (MPSS) ---------------------------------------------------------------
 *
 * After dada's SM8750 bring-up (superboyyy/hakios-arm64e-dada, redwood_adsp.c "dadampss", as mainline qcom_q6v5_pas.c
 * boots sm8750's modem), with popsicle's numbers (its tree: remoteproc-mss@04080000, "qcom,canoe-modem-pas"):
 * mpss_region@8aa00000 (0xeb00000), q6_mpss_dtb_region@99500000 (0x80000), the DSM regions dsm_partition_1@84a00000
 * (0x5500000) and dsm_partition_2@89f00000 (0xa80000) handed to the modem (assign_mem, VMID 0xF MSS_MSA), rails cx.lvl
 * and mss.lvl (dada: 384 and 320), the ways to memory (bcms()), AOP told (load_state), our SMP2P item 428 (smp2p-modem:
 * qcom,smem <435 428>, remote pid 1, IPCC client 2), modem_dtb (PAS 0x26) and modem (PAS 4) to TrustZone, then the
 * modem's item 435 watched for READY. Files: fw/modem.mdt, modem.bNN, modem_dtb.* (the phone's /vendor/modem_firmware).
 * Why (2026-11-04): Bluetooth hears at -108 dBm with earbuds next to it -- the antenna path is cut; dada starts the
 * modem before its Wi-Fi/BT. No GLINK/QRTR/rmtfs yet.
 */
#define MPSS_PAS                4
#define MPSS_DTB_PAS            0x26
#define MPSS_MEM                0x8aa00000u
#define MPSS_MEM_SIZE           0x0eb00000u
#define MPSS_DTB_MEM            0x99500000u
#define MPSS_DTB_MEM_SIZE       0x00080000u
#define SMEM_MPSS               1
#define IPCC_MPSS_CLIENT        2u
#define ITEM_SMP2P_MPSS         435
#define ITEM_SMP2P_MPSS_OURS    428
#define ITEM_MPSS_CRASH         421
#define SCM_ASSIGN_MEM          SCM_CALL(0x0c, 0x16)

volatile int hakios_mpss_state;         /* 0 not yet, 1 up (READY), -1 failed: hakios.bt.c's bt_mpss waits on it */
static struct mdt_image mpss_image, mpss_dtb_image;

static uint32_t
mpss_item(uint32_t item, uint32_t *size)
{
	static struct smem_item found[256];
	static const uint16_t hosts[2][2] = { { SMEM_US, SMEM_MPSS }, { SMEM_GLOBAL, SMEM_GLOBAL } };

	for (unsigned h = 0; h < 2; h++) {
		uint32_t cacheline = 0, partition_size = 0;
		uint32_t partition = smem_partition(hosts[h][0], hosts[h][1], &cacheline, &partition_size);
		unsigned count = partition ? smem_items(partition, cacheline, found, 256) : 0;

		for (unsigned i = 0; i < count && i < 256; i++) {
			if (found[i].item == item) {
				*size = found[i].size;
				return found[i].offset;
			}
		}
	}
	return 0;
}

/* a region of memory given to the modem (VMID 0xF MSS_MSA, read-write) from us (3 HLOS): Linux's qcom_scm_assign_mem */
static bool
mpss_assign(uint64_t address, uint64_t size)
{
	vm_offset_t page = 0;
	uint64_t answer = ~0ull, base;
	int32_t result;

	if (kmem_alloc(kernel_map, &page, PAGE_SIZE, KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		return false;
	}
	base = kvtophys(page);
	*(uint32_t *)(page + 0) = 3;                            /* src: HLOS */
	*(uint64_t *)(page + 64) = address;                     /* struct qcom_scm_mem_map_info */
	*(uint64_t *)(page + 72) = size;
	*(uint32_t *)(page + 128) = 0xf;                        /* dest: MSS_MSA, perm RW (6) */
	*(uint32_t *)(page + 132) = 6;
	*(uint64_t *)(page + 192) = 4;                          /* the arguments past the fourth: src size, dest, dest size, 0 */
	*(uint64_t *)(page + 200) = base + 128;
	*(uint64_t *)(page + 208) = 24;
	*(uint64_t *)(page + 216) = 0;
	for (vm_offset_t line = page; line < page + PAGE_SIZE; line += 64) {
		__asm__ volatile ("dc civac, %0" : : "r" (line));
	}
	settle();
	scm_x5 = base + 192;
	result = scm("to give memory to the modem", SCM_ASSIGN_MEM, 0x1117, base + 64, 16, base, &answer);
	scm_x5 = 0;
	printf("mpss: %#llx (%#llx bytes) to the modem: %d, %#llx\n", address, size, result, answer);
	kmem_free(kernel_map, page, PAGE_SIZE);
	return result == 0;
}

static uint32_t mpss_our_smp2p;                /* our SMP2P item's offset in SMEM, once made (its entry 1 = "ipa") */

/* our SMP2P item for the modem (428, partition 0/1), filled in as for the audio DSP; the modem's doorbells enabled */
static bool
mpss_our_item(void)
{
	uint32_t cacheline = 0, psize = 0, partition = smem_partition(SMEM_US, SMEM_MPSS, &cacheline, &psize), size = 0, item;
	uint32_t name[4] = { 0 };

	if (partition == 0) {
		printf("mpss: no partition for us and the modem\n");
		return false;
	}
	item = mpss_item(ITEM_SMP2P_MPSS_OURS, &size);
	if (item == 0 && (!our_item_make_as(partition, ITEM_SMP2P_MPSS_OURS) || (item = mpss_item(ITEM_SMP2P_MPSS_OURS, &size)) == 0)) {
		printf("mpss: our SMP2P item could not be made\n");
		return false;
	}
	/*
	 * (2026-11-14, mpss_ipa=1) the IPA's filter table item: SMEM_IPA_FILTER_TABLE (497), DT qcom,ipa-q6-smem-size 0x19000,
	 * which Android's IPA driver allocates in this partition at its probe (techpack dataipa ipa_smmu_ap_cb_probe()) for the
	 * modem to put its filter tables in; hakios.mpss.c step 6 makes it for the first phone. Without it every boot whose IPA
	 * could process (its resource groups written) reset the phone once the modem used the IPA (13:5x, mpss_ipa_regmask=4).
	 */
	/* (14:15: the modem allocates 497 itself on popsicle and asserted when ours was there -> ours only with mpss_ipa_item=1) */
	if (option("mpss_ipa") && option("mpss_ipa_item")) {
		uint32_t ipa_size = 0, ipa_item = mpss_item(497, &ipa_size);

		if (ipa_item != 0) {
			printf("mpss: ipa: the IPA's item 497 is there already (%u bytes)\n", ipa_size);
		} else if (our_item_make_size(partition, 497, 0x19000) && (ipa_item = mpss_item(497, &ipa_size)) != 0) {
			for (uint32_t at = 0; at < 0x19000; at += 4) {
				smem_poke(ipa_item + at, 0);
			}
			settle();
			printf("mpss: ipa: THE IPA'S ITEM 497 MADE (%u bytes at +%#x), zeroed: the modem's filter tables go there\n", ipa_size,
			    ipa_item);
		} else {
			printf("mpss: ipa: the IPA's item 497 could NOT be made\n");
		}
	}
	for (uint32_t at = 0; at < sizeof(struct smp2p); at += 4) {
		smem_poke(item + at, 0);
	}
	settle();
	smem_poke(item, SMP2P_MAGIC);
	smem_poke(item + SMP2P_AT_PROCESSORS, SMEM_US | SMEM_MPSS << 16);
	strlcpy((char *)name, OUR_ENTRY_STOP, sizeof(name));
	for (uint32_t word = 0; word < 4; word++) {
		smem_poke(item + SMP2P_AT_NAME(0) + 4 * word, name[word]);
	}
	/*
	 * (2026-11-14, mpss_ipa=1) a second entry, "ipa" (DT qcom,smp2p_map_ipa_1_out of the IPA): the IPA driver's answer to
	 * the modem's question whether the IPA's clock is on (Linux ipa_smp2p.c: bit 0 valid, bit 1 clock on), which the modem's
	 * IPA driver waits for (hakios.mpss.c step 6 makes the same for the first phone).
	 */
	/* (17:30) mpss_ipa_nos2p=1: the IPA up but this entry not published -- does the modem then hold its IPA init (and the
	 * phone not go down ~4 s into its boot)? */
	mpss_our_smp2p = item;
	if (option("mpss_ipa") && !option("mpss_ipa_nos2p") && !option("mpss_ipa_s2p_late")) {
		bzero(name, sizeof(name));
		strlcpy((char *)name, "ipa", sizeof(name));
		for (uint32_t word = 0; word < 4; word++) {
			smem_poke(item + SMP2P_AT_NAME(1) + 4 * word, name[word]);
		}
		/*
		 * (19:20) mpss_ipa_query=1: 0 at first, and 3 only once the modem asks (bit 0 of ITS "ipa" entry; answered by
		 * mpss_modem_watch_thread), as Linux's ipa_smp2p.c does. Published as 3 from the start the phone went down as soon
		 * as the modem's IPA driver began; not published (nos2p) the modem's IPA_CTL waited and asserted at 19 s.
		 */
		smem_poke(item + SMP2P_AT_VALUE(1), option("mpss_ipa_query") ? 0 : 3);
		mpss_our_smp2p = item;
		smem_poke(item + SMP2P_AT_COUNTS, 16 | 2u << 16);
	} else {
		smem_poke(item + SMP2P_AT_COUNTS, 16 | 1u << 16);
	}
	smem_poke(item + SMP2P_AT_VERSION, SMP2P_RESTART_ACKS << 8);
	settle();
	smem_poke(item + SMP2P_AT_VERSION, SMP2P_RESTART_ACKS << 8 | SMP2P_VERSION);
	settle();
	need(&ipcc);
	/* the modem's doorbells to us enabled: without them it never came up on dada (w125m..w129m; w130m READY in 1.7 s) */
	wr(ipcc.base + IPCC_ENABLE, IPCC_MPSS_CLIENT << 16 | IPCC_SMP2P);
	wr(ipcc.base + IPCC_ENABLE, IPCC_MPSS_CLIENT << 16 | IPCC_GLINK);
	wr(ipcc.base + IPCC_SEND, IPCC_MPSS_CLIENT << 16 | IPCC_SMP2P);
	printf("mpss: our SMP2P item (428) at %#lx, filled in; the modem's SMP2P doorbell rung\n", SMEM_PHYS + item);
	return true;
}

static bool
mpss_one_image(struct mdt_image *im)
{
	uint64_t written = 0, cleared = 0, wrong, answer = ~0ull;
	int32_t result;

	if (!mdt_load(im)) {
		printf("mpss: %s: not found or not right (fw/%s.mdt)\n", im->stem, im->stem);
		return false;
	}
	{
		uint64_t low = 0;

		if (!PE_parse_boot_argn("lowdma", &low, sizeof(low)) || low == 0) {
			printf("mpss: no lowdma= from the loader: the header would be above 4 GB, which TrustZone refuses\n");
			image_forget_one(im);
			return false;
		}
		low = (low + PAGE_SIZE - 1) & ~(uint64_t)(PAGE_SIZE - 1);   /* (UEFI gives 4 KB alignment; our pages are 16 KB) */
		pas_header_low = low + (im->pas == MPSS_PAS ? 0 : PAGE_SIZE);
	}
	if (!pas_take(im)) {
		pas_header_low = 0;
		image_forget_one(im);
		return false;
	}
	pas_header_low = 0;
	/*
	 * (11-14, the IPA resets: every one ends on "TrustZone takes the place of modem") mpss_pause=N: N seconds before the
	 * segments are written, before the start and after it, the IPA's state on each, so the last line fetched names the step.
	 */
	{
		extern void hakios_ipa55_watch(const char *when);
		uint32_t pause = 0;

		PE_parse_boot_argn("mpss_pause", &pause, sizeof(pause));
		im->pause = pause;
		if (pause != 0 && im->pas == MPSS_PAS) {
			printf("mpss: %s: PAUSE %u s before its segments are written\n", im->stem, pause);
			sleep_ms(pause * 1000);
			hakios_ipa55_watch("modem: before its segments");
		}
	}
	wrong = mdt_write(im, &written, &cleared);
	printf("mpss: %s: %u segments, %llu bytes written, %llu cleared, %llu words read back wrong\n", im->stem, im->segments,
	    written, cleared, wrong);
	image_forget_one(im);
	if (wrong != 0) {
		return false;
	}
	if (im->pause != 0 && im->pas == MPSS_PAS) {
		extern void hakios_ipa55_watch(const char *when);

		printf("mpss: %s: PAUSE %u s before it is authenticated and started\n", im->stem, im->pause);
		sleep_ms(im->pause * 1000);
		hakios_ipa55_watch("modem: written, before its start");
	}
	result = scm("to authenticate and start the image", SCM_PAS_AUTH_AND_RESET, SCM_ONE_VALUE, im->pas, 0, 0, &answer);
	printf("mpss: %s: authenticated and started (PAS %#x): %d, %#llx\n", im->stem, im->pas, result, answer);
	if (im->pause != 0 && im->pas == MPSS_PAS) {
		extern void hakios_ipa55_watch(const char *when);

		hakios_ipa55_watch("modem: right after its start");
	}
	return result == 0 && answer == 0;
}

static void
mpss_partition_census(void)
{
	static struct smem_item found[256];
	uint32_t cacheline = 0, psize = 0, partition = smem_partition(SMEM_US, SMEM_MPSS, &cacheline, &psize);
	unsigned count = partition ? smem_items(partition, cacheline, found, 256) : 0;
	char line[400];
	int n = 0;

	for (unsigned i = 0; i < count && i < 256 && n < (int)sizeof(line) - 16; i++) {
		n += snprintf(line + n, sizeof(line) - (size_t)n, " %u(%u)", found[i].item, found[i].size);
	}
	printf("mpss: the partition for us and the modem: at %#x, %#x bytes, %u items:%s\n", partition, psize, count, line);
}

static void
mpss_crash_reason(const char *when)
{
	uint32_t csize = 0, cat = mpss_item(ITEM_MPSS_CRASH, &csize);
	char reason[200] = { 0 };

	if (cat != 0) {
		(void)smem_peek(cat, reason, MIN(csize, sizeof(reason) - 1));
	}
	printf("mpss: %s: crash reason (item 421): %s\n", when, cat ? (reason[0] ? reason : "(empty)") : "(no item)");
}

/*
 * (16:05) the modem watched for 90 s on a thread of its own: its SMP2P state every 20 ms (a line on each change, FATAL
 * included) and its crash reason (item 421) every 500 ms once it has words in it -- whether the modem fell over first
 * when the phone went down with the IPA running (11-14 P, Q: ~4 s after the IPA's setup, past the modem's mcfg reads).
 */
/*
 * (11-14 21:00) the modem's watchdog (DT remoteproc-mss interrupts "wdog" = GIC SPI 0x108, edge): nobody here answered its
 * bark, and an unanswered bark becomes a bite, which may take the whole phone down -- a modem hung (on the IPA?) would leave
 * no FATAL and no crash text, as the resets do. mpss_wdog=1: the bark is counted (and the line masked) from the interrupt;
 * mpss_modem_watch_thread then says so and stops the modem through TrustZone (PAS shutdown), as Linux's q6v5 does.
 */
#define MPSS_WDOG_INTID         (32 + 0x108)
static volatile uint32_t mpss_wdog_barks;

extern kern_return_t gic_v3_spi_attach(uint32_t intid, bool edge, void (*handler)(void *context, uint32_t intid), void *context);
extern void gic_v3_spi_mask(uint32_t intid);

static void
mpss_wdog_interrupt(__unused void *context, uint32_t intid)
{
	mpss_wdog_barks++;
	gic_v3_spi_mask(intid);
}

static void
mpss_modem_watch_thread(__unused void *arg, __unused wait_result_t w)
{
	uint32_t last = ~0u, at = 0, size = 0, last_word = 0, last_ipa = ~0u, barks = 0, late_ms = 8000;
	bool answered = false, late_done = !option("mpss_ipa_s2p_late");

	PE_parse_boot_argn("mpss_ipa_s2p_ms", &late_ms, sizeof(late_ms));
	for (uint32_t t = 0; t < 90000; t += 20) {
		struct smp2p words;
		uint32_t state = 0;

		/*
		 * (11-14 21:10) mpss_ipa_s2p_late=1: our "ipa" entry (the modem's cue to start its IPA driver) added only now, at
		 * mpss_ipa_s2p_ms (default 8 s after the modem's start), long after our IPA setup; value 0 as Android's.
		 */
		if (!late_done && t >= late_ms && mpss_our_smp2p != 0) {
			uint32_t name[4] = { 0 };

			strlcpy((char *)name, "ipa", sizeof(name));
			for (uint32_t word = 0; word < 4; word++) {
				smem_poke(mpss_our_smp2p + SMP2P_AT_NAME(1) + 4 * word, name[word]);
			}
			smem_poke(mpss_our_smp2p + SMP2P_AT_VALUE(1), 0);
			settle();
			smem_poke(mpss_our_smp2p + SMP2P_AT_COUNTS, 16 | 2u << 16);
			settle();
			wr(ipcc.base + IPCC_SEND, IPCC_MPSS_CLIENT << 16 | IPCC_SMP2P);
			late_done = true;
			tell("mpss: mwatch: +%u ms: OUR \"ipa\" SMP2P ENTRY ADDED NOW (late), value 0; the modem's doorbell rung\n", t);
		}

		if (mpss_wdog_barks != barks) {
			uint64_t answer = ~0ull;
			int32_t result;

			barks = mpss_wdog_barks;
			tell("mpss: mwatch: +%u ms: THE MODEM'S WATCHDOG BARKED (%u): the modem is hung; stopping it before it bites\n", t, barks);
			mpss_crash_reason("mwatch: at the bark");
			result = scm("to stop the hung modem", SCM_PAS_SHUTDOWN, SCM_ONE_VALUE, 4 /* MPSS_PAS */, 0, 0, &answer);
			tell("mpss: mwatch: the modem stopped through TrustZone: %d, %#llx\n", result, answer);
		}

		if (at == 0) {
			at = mpss_item(ITEM_SMP2P_MPSS, &size);
		}
		if (at != 0 && smem_peek(at, &words, sizeof(words)) && words.magic == SMP2P_MAGIC) {
			int e = smp2p_entry(&words, "ipa");

			state = dsp_state(&words);
			/* the modem's "ipa" entry (Linux: bit 0 clock query, bit 1 setup ready); its query answered with ours = 3 */
			if (e >= 0 && words.entry[e].value != last_ipa) {
				last_ipa = words.entry[e].value;
				tell("mpss: mwatch: +%u ms: the modem's \"ipa\" entry %#x%s%s\n", t, last_ipa, (last_ipa & 1) ? " CLOCK QUERY" : "",
				    (last_ipa & 2) ? " SETUP READY" : "");
			}
			if (e >= 0 && (last_ipa & 1) && !answered && mpss_our_smp2p != 0 && option("mpss_ipa_query")) {
				smem_poke(mpss_our_smp2p + SMP2P_AT_VALUE(1), 3);
				settle();
				wr(ipcc.base + IPCC_SEND, IPCC_MPSS_CLIENT << 16 | IPCC_SMP2P);
				answered = true;
				tell("mpss: mwatch: +%u ms: answered: the IPA's clock is on (our \"ipa\" entry = 3, doorbell rung)\n", t);
			}
		}
		if (state != last) {
			tell("mpss: mwatch: +%u ms: the modem's state %#x%s%s%s\n", t, state, (state & 2) ? " READY" : "", (state & 4) ? " HANDOVER" : "",
			    (state & 1) ? " FATAL" : "");
			last = state;
		}
		if (t % 500 == 0) {
			uint32_t csize = 0, cat = mpss_item(ITEM_MPSS_CRASH, &csize), word = 0;

			if (cat != 0 && smem_peek(cat, &word, sizeof(word)) && word != 0 && word != last_word) {
				last_word = word;
				mpss_crash_reason("mwatch: the modem wrote a crash reason");
			}
		}
		delay_for_interval(20, NSEC_PER_MSEC);
	}
	printf("mpss: mwatch: done (90 s)\n");
}

/*
 * The IPA once its firmware runs (mpss_ipa=1): (step B) v5.5's local memory, resource groups, route and timers
 * (hakios.mpss.c); (step 2) this processor's channels, endpoints and the IPA's tables (hakios.ipa.c, GSI 5.0: every
 * route/filter entry pointing at a zero rule), then en1 on them. mpss_ipa_nodata=1 (or modem_ipa_data_off=1): no data
 * path. False only for mpss_ipa_only=1 (a bisection: the IPA's state every 2 s for 60 s, and the modem never started).
 */
static bool ipa_fw_up;

static bool
mpss_ipa55_setup(const char *when)
{
	extern void hakios_mpss_ipa55_prepare(void);
	extern void hakios_mpss_ipa55_faults(const char *when);
	extern bool hakios_ipa_data_setup55(void);
	extern void hakios_cell_attach(void);
	extern void hakios_ipa55_watch(const char *when);
	char line[64];

	printf("mpss: ipa: set up %s\n", when);
	hakios_mpss_ipa55_prepare();
	hakios_mpss_ipa55_faults("after the v5.5 setup");
	if (!option("mpss_ipa_nodata") && hakios_ipa_data_setup55()) {
		hakios_cell_attach();
	}
	hakios_mpss_ipa55_faults("after this processor's data path");
	if (option("mpss_ipa_only")) {
		for (unsigned s = 0; s <= 60; s += 2) {
			snprintf(line, sizeof(line), "%u s, no modem", s);
			hakios_ipa55_watch(line);
			hakios_mpss_ipa55_faults(line);
			sleep_ms(2000);
		}
		printf("mpss: ipa: 60 s with the IPA set up and no modem: THE PHONE STAYED UP (mpss_ipa_only); the modem is not started\n");
		hakios_mpss_state = -1;
		return false;
	}
	snprintf(line, sizeof(line), "set up %s", when);
	hakios_ipa55_watch(line);
	return true;
}

/*
 * The IPA before (or, mpss_ipa_after=1, after) the modem: its clock and way to memory, its SMMU context, its firmware
 * (ipa_fws, image 15), then mpss_ipa55_setup() unless mpss_ipa_late=1. False: the modem is not to be started (mpss_ipa_only).
 */
static bool
mpss_ipa_bringup(void)
{
	/*
	 * IP0 = the IPA's clock; SN3 = qnm_aggre2_noc, the bridge from the aggre2 NoC (where the IPA is the master qxm_ipa)
	 * into the system NoC on the IPA's way to memory (Linux sm8750.c; popsicle = canoe, the same NoCs: DT ipa_to_llcc
	 * aggre_noc -> gem_noc). The rest of that way (SN0, SH0, MC0, ACV) is voted by bcms() above; SN3 was not, and every
	 * boot with the IPA running reset the phone a few seconds in (13:05-13:1x).
	 */
	/* (19:30) mpss_ipa_ip0=N: the IPA clock's vote (BCM y = rate / cmd-db unit; Linux asks 120 MHz; 1 = the lowest level) */
	static struct bcm_vote ipa_clock[] = { { "IP0", 0, 1 }, { "SN3", 0x400, 0x400 } };

	PE_parse_boot_argn("mpss_ipa_ip0", &ipa_clock[0].y, sizeof(ipa_clock[0].y));
	static struct mdt_image ipa_image;
	extern void hakios_mpss_ipa55_smmu(void);

	printf("mpss: ipa: the IPA's clock and way to memory (BCM IP0, SN3): %s\n",
	    bcm_votes(ipa_clock, sizeof(ipa_clock) / sizeof(ipa_clock[0]), true) ? "voted on" : "NOT VOTED");
	/* (13:05: without it the phone went down after the modem came up) the IPA's SMMU streams 0x4a0 / 0x4a2 (hakios.mpss.c) */
	if (!option("mpss_ipa_smmu_off")) {
		hakios_mpss_ipa55_smmu();
	}
	ipa_image.stem = "ipa_fws";
	ipa_image.pas = 15;
	ipa_image.memory = 0x99590000u;
	ipa_image.memory_size = 0xa000u;
	/* (20:10) mpss_ipa_nofw=1: the IPA clocked and mapped, the SMP2P entry there, but its firmware NOT loaded -- does the
	 * modem's IPA init still reset the phone (its register accesses) or not (then the GSI firmware's work for it does)? */
	if (option("mpss_ipa_nofw")) {
		printf("mpss: ipa: its firmware NOT loaded (mpss_ipa_nofw)\n");
		return true;
	}
	if (mpss_one_image(&ipa_image)) {
		extern void hakios_mpss_ipa55_prepare(void);

		printf("mpss: ipa: its firmware (ipa_fws, image 15, at 0x99590000): LOADED AND STARTED\n");
		/* (12:40: touched 50 ms after the start, the phone went down; with 8 s pauses (mpss_ipa_slow) all went well) */
		/* (15:40) the 2 s spent watching the SMMU's global faults (an IPA stream that no match takes) */
		{
			extern void hakios_mpss_smmu_watch(const char *when, unsigned ms);

			hakios_mpss_smmu_watch("after the IPA's firmware", 2000);
		}
		ipa_fw_up = true;
		/*
		 * (15:15) mpss_ipa_late=1: the registers and our data path only once TrustZone has started the modem. Every boot with
		 * them written before died within 8 s of TrustZone's memory setup for the modem (mpss_pause: before a byte of it was
		 * written), while 60 s with no modem were fine (mpss_ipa_only); the firmware alone before the modem was fine too.
		 */
		if (!option("mpss_ipa_late") && !mpss_ipa55_setup("before the modem")) {
			return false;
		}
	} else {
		printf("mpss: ipa: its firmware (ipa_fws, image 15, at 0x99590000): NOT STARTED\n");
	}
	return true;
}

/* (17:10) mpss_ipa_after_share=1: the IPA on a thread of its own, started by hakios.mpss.c once the rmtfs buffer is shared */
static void
mpss_ipa_after_share_thread(__unused void *arg, __unused wait_result_t w)
{
	extern void hakios_mpss_smmu_watch_start(unsigned seconds);

	printf("mpss: ipa: the rmtfs buffer is dealt with: the IPA now\n");
	(void)mpss_ipa_bringup();
	hakios_mpss_smmu_watch_start(90);
	thread_terminate(current_thread());
}

static void
mpss_ipa_after_share(void)
{
	thread_t thread;

	if (kernel_thread_start(mpss_ipa_after_share_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}

static void
mpss_body(void)
{
	uint32_t delay_ms = 0, assign = 1, last = ~0u, at = 0, size = 0, wait_ready = 30, cx_level = 384, mss_level = 320;
	uint64_t began;

	PE_parse_boot_argn("mpss_delay_ms", &delay_ms, sizeof(delay_ms));
	PE_parse_boot_argn("mpss_assign", &assign, sizeof(assign));
	PE_parse_boot_argn("mpss_cx", &cx_level, sizeof(cx_level));
	PE_parse_boot_argn("mpss_mss", &mss_level, sizeof(mss_level));
	PE_parse_boot_argn("mpss_wait", &wait_ready, sizeof(wait_ready));
	if (delay_ms) {
		sleep_ms(delay_ms);
	}
	printf("mpss: the modem (mpss=1): booting it\n");
	if (mpss_item(ITEM_SMP2P_MPSS, &size) != 0) {
		printf("mpss: its SMP2P item is already there: it ran before this kernel; not started again\n");
		hakios_mpss_state = -1;
		return;
	}
	if (assign) {
		(void)mpss_assign(0x84a00000ull, 0x5500000ull);
		(void)mpss_assign(0x89f00000ull, 0xa80000ull);
	}
	if (!option("mpss_nobcm")) {
		bcms(true);
	}
	printf("mpss: rails cx.lvl %u, mss.lvl %u: %s\n", cx_level, mss_level, rails_named2("cx.lvl", cx_level, "mss.lvl", mss_level) ?
	    "voted" : "NOT VOTED");
	printf("mpss: AOP: %s\n", mailbox_send("{class: image, res: load_state, name: modem, val: on}") ? "told" : "NOT TOLD");
	(void)mpss_our_item();
	/*
	 * (2026-11-14, cellular data on popsicle) boot-arg mpss_ipa=1: the IPA's clock (BCM IP0, Linux clk-rpmh RPMH_IPA_CLK:
	 * vote y=1) and its firmware (popsicle's /vendor/firmware_mnt/image/ipa_fws, image 15 = DT qcom,ipa_fws pas-id, into the
	 * IPA's memory-region ipa_gsi_region@99590000, 0xa000) before the modem, as Android's IPA driver does. Popsicle's IPA is
	 * v5.5 (DT qcom,ipa-hw-ver 0x18); nothing of its registers is touched here yet (STATUS "IPA IS v5.5").
	 */
	if (option("mpss_census")) {
		extern void hakios_mpss_smmu_census(const char *when);

		hakios_mpss_smmu_census("before the modem");
	}
	if (option("mpss_ipa") && option("mpss_ipa_after_share")) {
		extern void (*hakios_mpss_after_share)(void);

		hakios_mpss_after_share = mpss_ipa_after_share;
	} else if (option("mpss_ipa") && !option("mpss_ipa_after") && !mpss_ipa_bringup()) {
		return;
	}
	mpss_dtb_image.stem = "modem_dtb";
	mpss_dtb_image.pas = MPSS_DTB_PAS;
	mpss_dtb_image.memory = MPSS_DTB_MEM;
	mpss_dtb_image.memory_size = MPSS_DTB_MEM_SIZE;
	mpss_image.stem = "modem";
	mpss_image.pas = MPSS_PAS;
	mpss_image.memory = MPSS_MEM;
	mpss_image.memory_size = MPSS_MEM_SIZE;
	if (option("mpss_wdog")) {
		printf("mpss: the modem's watchdog interrupt (%u) %s\n", MPSS_WDOG_INTID,
		    gic_v3_spi_attach(MPSS_WDOG_INTID, true, mpss_wdog_interrupt, NULL) == KERN_SUCCESS ? "is watched" : "COULD NOT BE ATTACHED");
	}
	if ((!option("mpss_nodtb") && !mpss_one_image(&mpss_dtb_image)) || !mpss_one_image(&mpss_image)) {
		printf("mpss: THE MODEM WAS NOT STARTED\n");
		hakios_mpss_state = -1;
		return;
	}
	/* (15:25) mpss_ipa_after=1: the IPA only once TrustZone has set up and started the modem (every reset came at or right
	 * after its memory setup for the modem while the IPA ran: 11-14 H to M) */
	if (option("mpss_census")) {
		extern void hakios_mpss_smmu_census(const char *when);

		sleep_ms(500);
		hakios_mpss_smmu_census("500 ms after the modem's start");
	}
	if (option("mpss_ipa") && option("mpss_ipa_after")) {
		extern void hakios_mpss_smmu_watch(const char *when, unsigned ms);

		extern void hakios_mpss_smmu_watch_start(unsigned seconds);

		thread_t mwatch;

		if (kernel_thread_start(mpss_modem_watch_thread, NULL, &mwatch) == KERN_SUCCESS) {
			thread_deallocate(mwatch);
		}
		(void)mpss_ipa_bringup();
		hakios_mpss_smmu_watch_start(90);
		hakios_mpss_smmu_watch("after the IPA's setup, the modem running", 1000);
	}
	if (ipa_fw_up && option("mpss_ipa_late")) {
		(void)mpss_ipa55_setup("right after the modem's start");
	}
	mpss_tz_over = true;            /* (12377) the audio DSP may ask TrustZone now */
	began = now_us();
	while (now_us() - began < (uint64_t)wait_ready * 1000000ull) {
		struct smp2p words;
		uint32_t state = 0;

		if (at == 0) {
			at = mpss_item(ITEM_SMP2P_MPSS, &size);
		}
		if (at != 0 && smem_peek(at, &words, sizeof(words)) && words.magic == SMP2P_MAGIC) {
			int e = smp2p_entry(&words, "slave-kernel");

			state = e < 0 ? 0 : words.entry[e].value;
		}
		if (state != last) {
			printf("mpss: after %llu ms: its SMP2P item %s, state %#x%s%s%s\n", (now_us() - began) / 1000, at ? "there" : "not there",
			    state, (state & 2) ? " READY" : "", (state & 4) ? " HANDOVER" : "", (state & 1) ? " FATAL" : "");
			last = state;
		}
		if (state & 1) {
			mpss_crash_reason("THE MODEM FAILED");
			hakios_mpss_state = -1;
			return;
		}
		if (state & 2) {
			printf("mpss: THE MODEM IS UP (READY after %llu ms)\n", (now_us() - began) / 1000);
			hakios_mpss_state = 1;
			if (option("mpss_ipa")) {
				extern void hakios_mpss_ipa55_faults(const char *when);

				hakios_mpss_ipa55_faults("when the modem is up");
			}
			{
				/* GLINK, QRTR, the rmtfs server and DMS online: the redwood driver's steps 8..11 (mpss_link=0: not) */
				extern void hakios_mpss_attach(void);
				uint32_t link = 1;

				PE_parse_boot_argn("mpss_link", &link, sizeof(link));
				if (link) {
					hakios_mpss_attach();
				}
			}
			return;
		}
		sleep_ms(20);
	}
	printf("mpss: no READY from the modem in %u s\n", wait_ready);
	mpss_partition_census();
	mpss_crash_reason("no READY");
	hakios_mpss_state = -1;
}

static void
mpss_thread(void *arg __unused, wait_result_t w __unused)
{
	wait_for_fw("modem_dtb.mdt");  /* (popsicle 2026-11-27) root_apfs=: not on the boot image */
	wait_for_fw("modem.mdt");
	mpss_body();
	mpss_tz_over = true;            /* (12377) also when it gave up early */
	thread_terminate(current_thread());
}

/* popsicle or redwood, by adsp_phone (also for the modem's start, which comes before hakios_sm8850_adsp_init) */
static void
adsp_phone_numbers(void)
{
	uint32_t phone = 2;     /* (12377: popsicle's file; adsp_phone=1 would be the first phone's numbers) */

	PE_parse_boot_argn("adsp_phone", &phone, sizeof(phone));
	popsicle = phone == 2;
}

/* Called while the system starts (bsd/dev/hakios.input.c), BEFORE Bluetooth's steps: boot-arg mpss=1 (popsicle only). */
void
hakios_sm8850_adsp_mpss_start(void)
{
	uint32_t on = 0;
	thread_t thread;

	if ((!PE_parse_boot_argn("mpss", &on, sizeof(on)) || on != 1) && !option("cell")) {
		return;
	}
	adsp_phone_numbers();
	if (!popsicle) {
		printf("mpss: mpss=1 is for popsicle (adsp_phone=2)\n");
		return;
	}
	smem_phys = 0x81d00000UL;
	cmd_db_phys = 0x81c60000UL;
	ipcc.phys = 0x01106000;
	rsc.phys = 0x18920000;
	tcs_wait = 0x20;
	tcs_control = 0x24;
	tcs_status = 0x28;
	tcs_enabled = 0x2c;
	tcs_command = 0x34;
	tcs_stride = 24;
	mpss_starting = true;           /* (12377) the audio DSP waits for its TrustZone work */
	if (kernel_thread_start(mpss_thread, NULL, &thread) != KERN_SUCCESS) {
		mpss_tz_over = true;
		printf("mpss: no thread\n");
		hakios_mpss_state = -1;
		return;
	}
	thread_deallocate(thread);
	printf("mpss: the modem is being brought up on a thread of its own (mpss=1)\n");
}

/* Called while the system starts (bsd/dev/hakios.input.c), after the Wi-Fi's start has been set going. */
void
hakios_sm8850_adsp_init(void)
{
	uint32_t on = 0;
	thread_t thread;

	PE_parse_boot_argn("adsp_step", &last_step, sizeof(last_step));
	if (last_step == 0 && (!PE_parse_boot_argn("adsp", &on, sizeof(on)) || on != 1)) {
		return;
	}
	adsp_phone_numbers();
	/* (2026-12-02) frpc=1: the DSP's FastRPC channel answered (board/fastrpc_sm8850.h); otherwise left unanswered as before */
	PE_parse_boot_argn("frpc", &frpc_level, sizeof(frpc_level));
	if (frpc_level == 0 || !popsicle) {
		frpc_level = 0;
		glink.channel[CHANNEL_FASTRPC].name = "(fastrpc: frpc=0)";
	}
	/* (2026-12-02) ssc=3: the hub's motion samples for iOS -- hw.sensors.hid/.motion/.gyro said now, before backboardd */
	{
		extern void hakios_imu_external_begin(void);
		uint32_t ssc = 0;

		if (popsicle && PE_parse_boot_argn("ssc", &ssc, sizeof(ssc)) && ssc >= 3) {
			hakios_imu_external_begin();
		}
	}
	if (popsicle) {
		smem_phys = 0x81d00000UL;
		cmd_db_phys = 0x81c60000UL;
		ipcc.phys = 0x01106000;
		rsc.phys = 0x18920000;
		tcs_wait = 0x20;
		tcs_control = 0x24;
		tcs_status = 0x28;
		tcs_enabled = 0x2c;
		tcs_command = 0x34;
		tcs_stride = 24;
		adsp_memory = 0xa1400000u;
		adsp_memory_size = 0x05580000u;
		printf("adsp: the Xiaomi 17 Pro Max's audio DSP (adsp_phone=2)\n");
	} else if (pe_arm_get_soc_base_phys() != HAKIOS_SOC_BASE) {
		printf("adsp: adsp=1 and adsp_step=N are for the phone's audio DSP, and this is not the phone\n");
		return;
	}
	if (last_step == 0) {
		/* all of it, on a thread of its own, and left up */
		last_step = STEPS;
		keep = true;
		quiet = true;
		pause_ms = 0;
		listen_seconds = 1;
		new_from = STEPS + 1;
		if (kernel_thread_start(whole_thread, NULL, &thread) != KERN_SUCCESS) {
			printf("adsp: no thread: the audio DSP is not brought up\n");
			return;
		}
		thread_deallocate(thread);
		tell("adsp: the audio DSP is being brought up beside the system's start (adsp=1)\n");
		return;
	}
	if (last_step > STEPS) {
		last_step = STEPS;
	}
	keep = option("adsp_keep");
	quiet = option("adsp_quiet");          /* only what tell() says reaches the loader's log */
	new_from = last_step;
	PE_parse_boot_argn("adsp_new", &new_from, sizeof(new_from));
	PE_parse_boot_argn("adsp_pause", &pause_ms, sizeof(pause_ms));
	printf("adsp: steps up to %u; those from %u on are new and wait %u ms after each announcement\n", last_step, new_from,
	    pause_ms);
	run_steps();
	if (option("adsp_return")) {
		printf("adsp: back to the loader (adsp_return)\n");
		loader_return();
	}
	printf("adsp: the system goes on starting\n");
}
