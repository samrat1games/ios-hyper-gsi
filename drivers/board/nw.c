/*
 * nw.c (popsicle, 12377, 2026-11-24): our iOS 16.5 bsd/dev/hakios.nw.c on upstream's 12377 kernel, made by
 * Desktop/XiaomiOS/work/port-wifi27.py: board feature "wifi-peach", boot-arg nw=1. The runtime's object is
 * ~/port/wifi-dada/xnu-deps/build/ath12k/out/ath12k.o, linked by kernel/build.sh when it is there (PEACH_OBJECT).
 * Edit the script, not this file.
 */
/*
 * The board side of the new Wi-Fi runtime (UniXNU's Ath12kWifi over Linux 7.0.14's ath12k, built by
 * ~/port/wifi-dada/tools/mk-ath12k.sh; kernel built with HAKIOS_LX=nw). That object brings the chip's MHI, QMI and WMI
 * up by itself; this file gives it what it asks of the board (include/nw_abi.h): a clock, memory the radio can reach,
 * the radio's configuration space and registers, firmware files, and the 18 hakios_dada_wifi_* hooks of its patches
 * (all at their defaults, which is what its own board has without boot-args). The radio is powered, its link
 * trained and its memory mapped by bsd/dev/hakios.pcie.c (hakios_pcie_radio_start); interrupts are polled by the
 * runtime itself (nw_wifi_step), so no GIC code is needed. Started from hakios_lx_start() when the object is linked.
 */
#include <kern/clock.h>
#include <kern/kalloc.h>
#include <kern/locks.h>
#include <kern/thread.h>
#include <sys/errno.h>
#include <sys/param.h>
#include <sys/proc.h>
#include <sys/board/net.h>
#include <sys/board/sta.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <mach/vm_param.h>
#include <pexpert/pexpert.h>
#include <sys/systm.h>
#include <sys/conf.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <miscfs/devfs/devfs.h>
#include <vm/vm_kern.h>
#include <vm/vm_kern_xnu.h>          /* (12377: kmem_alloc, KMA_*) */
#include <vm/memory_types.h>
#include <sys/kauth.h>              /* (2026-11-27, the radio's files from the root too) */
#include <sys/vnode.h>
#include <sys/vnode_internal.h>

#include <stdint.h>
#include <stddef.h>

#include "cache.h"
#include "kernel.h"          /* (ml_io_map_unmappable, kvtophys: as XNU defines them) */
#include "log.h"

/*
 * (12377) every boot-arg of this file through hakios_nw_bootarg() (the end of this file): nw=1 stands for the set 16.5's
 * start-ios.ps1 -WiFi gave -- the kernel's command line keeps 607 characters
 */
#define PE_parse_boot_argn(name, value, size) hakios_nw_bootarg((name), (value), (int)(size))
bool hakios_nw_bootarg(const char *name, void *value, int size);
void hakios_peach_init(void);
int hakios_nw_start(void);
static inline void
hakios_dcache_to_memory(const void *va, size_t length)
{
	hakios_cache_flush((uintptr_t)va, (uintptr_t)va + length);
}

struct lx_platform {
	uint64_t (*now_ms)(void);
	void (*sleep_ms)(unsigned int ms);
	void (*poll)(void);
	void (*log)(int level, const char *line);
	void (*halt)(void);
	void *(*alloc)(size_t n);
	void (*free)(void *p);
	void *(*dma_alloc)(size_t n, uint64_t *bus);
	void (*dma_free)(size_t n, void *p, uint64_t bus);
	uint64_t (*dma_map)(void *p, size_t n, int dir);
	void (*dma_sync)(uint64_t bus, size_t n, int dir);
	int (*fw_get)(const char *name, const uint8_t **data, size_t *size);
};
struct nw_board {
	void *bar; size_t bar_len;
	uint16_t device_id, msi_cap; int irq_base;
	int (*cfg_read)(int off, int size, uint32_t *v);
	int (*cfg_write)(int off, int size, uint32_t v);
	int (*msi_target)(uint32_t *lo, uint32_t *hi, uint32_t *data);
	void *(*map_phys)(uint64_t pa, size_t n);
};
struct nw_wifi_stats { uint32_t stage, scans, frames, beacons, bss_seen; int last_err; };
struct nw_bss_info {
	uint8_t bssid[6]; uint8_t ssid_len; uint8_t ssid[32];
	uint32_t freq_mhz; int8_t signal_dbm; uint16_t caps, beacon_int; uint32_t age_ms;
	uint16_t ie_len; uint8_t ie[384];
};
struct nw_wifi_events {
	void (*scan_done)(void);
	void (*connect_done)(int result);
	void (*link_lost)(int reason);
	void (*rx)(const uint8_t *eth, size_t len);
};

/*
 * (12377) The runtime's names, defined weak here: ath12k.o's own take their place when kernel/build.sh links it (as lx.c's
 * lx_start() for ath11k.o). Without it these stand-ins say no, and nw_wifi_stats.last_err keeps NW_ABSENT -- what tells.
 */
#define NW_ABSENT (-0x4e5741)
__attribute__((weak)) struct nw_wifi_stats nw_wifi_stats = { .last_err = NW_ABSENT };
static bool
nw_runtime_present(void)
{
	return nw_wifi_stats.last_err != NW_ABSENT;
}
/* the Wi-Fi runtime's stage (6 = scanning, the firmware up), -1 without the runtime: hakios.bt.c waits for it (bt_waitwifi) */
int hakios_nw_wifi_stage(void);
int
hakios_nw_wifi_stage(void)
{
	return nw_runtime_present() ? (int)nw_wifi_stats.stage : -1;
}
__attribute__((weak)) volatile uint64_t nw_wifi_where[4];
int nw_wifi_start(const struct lx_platform *p, const struct nw_board *b);
int nw_wifi_step(void);
void nw_wifi_set_events(const struct nw_wifi_events *ev);
int nw_wifi_scan(const uint8_t *ssid, size_t len);
int nw_wifi_bss_count(void);
int nw_wifi_bss_get(int i, struct nw_bss_info *out);
void nw_wifi_rx_state(char *b, int n);
void nw_wifi_ring_state(char *b, int n);
void nw_wifi_tx_reasons(char *b, int n);
void nw_wifi_restart_failed(void);
__attribute__((weak)) int nw_wifi_start(__unused const struct lx_platform *p, __unused const struct nw_board *b) { return ENXIO; }
__attribute__((weak)) int nw_wifi_step(void) { return 0; }
__attribute__((weak)) void nw_wifi_set_events(__unused const struct nw_wifi_events *ev) { }
__attribute__((weak)) int nw_wifi_scan(__unused const uint8_t *ssid, __unused size_t len) { return ENXIO; }
__attribute__((weak)) int nw_wifi_bss_count(void) { return 0; }
__attribute__((weak)) int nw_wifi_bss_get(__unused int i, __unused struct nw_bss_info *out) { return -1; }
__attribute__((weak)) void nw_wifi_rx_state(char *b, int n) { if (n > 0) { b[0] = 0; } }
__attribute__((weak)) void nw_wifi_ring_state(char *b, int n) { if (n > 0) { b[0] = 0; } }
__attribute__((weak)) void nw_wifi_tx_reasons(char *b, int n) { if (n > 0) { b[0] = 0; } }
__attribute__((weak)) void nw_wifi_restart_failed(void) { }
__attribute__((weak)) uint32_t nw_wifi_reg_read(__unused uint32_t off) { return 0xdeadbeefu; }	/* mk-ath12k.sh 39 */
void nw_wifi_crash_look(void);
__attribute__((weak)) void nw_wifi_crash_look(void) { }	/* mk-ath12k.sh 41 (build-wrddm.sh) */

extern bool hakios_pcie_radio_start(void);
extern void hakios_pcie_bar0(uint64_t *physical, uint64_t *size);
extern uint32_t hakios_pcie_config_read(uint32_t offset, uint32_t size);
extern void hakios_pcie_config_write(uint32_t offset, uint32_t size, uint32_t value);
extern uint64_t hakios_pcie_dma_map(vm_offset_t va, uint64_t size);
extern void hakios_dcache_to_memory(const void *address, size_t length);
static int nw_firmware(const char *name, const void **data, unsigned long *size);   /* (12377: 16.5's hakios.lx.c) */
static void *nw_map_registers(unsigned long long physical, unsigned long size);
extern void hakios_pcie_dma_faults(uint32_t *fsr, uint64_t *far);
extern void hakios_pcie_dma_fault_record(uint32_t *fsr, uint64_t *far, uint32_t *fsynr0);
extern void hakios_pcie_error_words(uint32_t w[2][8]);
extern void hakios_pcie_gpio_set(unsigned pin, bool high);
extern int hakios_pcie_gpio_get(unsigned pin);

#define PIN_HOST_SOL 204        /* popsicle.dts: wlan-host-sol-gpio = <tlmm 0xcc>, wlan-dev-sol-gpio = <tlmm 0xcd> */
#define PIN_DEV_SOL  205

#define say(...) hakios_say("nw: " __VA_ARGS__)
/* (12377) the runtime's own lines: the kernel's log (the loader gets it at the run's end); nw_loud=1: the loader's too */
static bool nw_loud(void);
#define NW_RUNTIME_SAY(...) do { if (nw_loud()) { hakios_say(__VA_ARGS__); } else { printf(__VA_ARGS__); } } while (0)

/*
 * A line straight into the loader's log (not hakios_wifi_say: once iOS runs that one keeps its lines to itself, "quiet"), for the few
 * that tell how the radio is doing during an iOS boot (2026-11-07)
 */
extern void loader_log_line(const char *line);
static void nw_note(const char *format, ...) __printflike(1, 2);

/*
 * (2026-12-04) the radio's SMMU bank's fault record into the log: at SOL falls and whenever it changes (the alive beat). A refused
 * DMA of the radio's can stop the chip without a word from its firmware -- the 12-01 deaths never had this read.
 */
/*
 * (2026-12-04) both ends' PCIe device control (MPS bits 7:5, MRRS 14:12) / status and AER words: the firmware's TX DMA engine
 * stalls at the deaths ("TXDMA WDOG"); lost or refused read completions would show here (UNC bits 14 completion timeout,
 * 16 unexpected completion, 18 malformed TLP, 20 unsupported request; the header is the first one's)
 */
/* (2026-12-05) the root port's receive side (build-rootdbg.sh): credits / queue / PARF status */
extern void hakios_pcie_root_debug(uint32_t w[16]);
static void
nw_root_note(const char *why)
{
	uint32_t r[16];

	hakios_pcie_root_debug(r);
	nw_note("nw: pcie root (%s): PLDBG %#x %#x TXFC P %#x NP %#x CPL %#x QUEUE %#x | PARF PM %#x %#x INT %#x ST %#x INT2 %#x "
	    "WRHALT %#x BDFHALT %#x LTSSM %#x L1n %u L0sn %u\n", why, r[0], r[1], r[2], r[3], r[4], r[5], r[6], r[7], r[8], r[9],
	    r[10], r[11], r[12], r[13], r[14], r[15]);
}

static void
nw_aer_note(const char *why, bool always)
{
	static uint32_t last[2][8];
	uint32_t w[2][8];

	hakios_pcie_error_words(w);
	if (!always && memcmp(w, last, sizeof(w)) == 0) {
		return;
	}
	memcpy(last, w, sizeof(w));
	for (int s = 0; s < 2; s++) {
		nw_note("nw: pcie (%s): %s DEVCTL %#x (MPS %u, MRRS %u) DEVSTS %#x DEVCTL2 %#x UNC %#x COR %#x HDR %08x %08x %08x %08x\n",
		    why, s ? "radio" : "root", w[s][0] & 0xffff, 128u << ((w[s][0] >> 5) & 7), 128u << ((w[s][0] >> 12) & 7),
		    w[s][0] >> 16, w[s][1], w[s][2], w[s][3], w[s][4], w[s][5], w[s][6], w[s][7]);
	}
	nw_root_note(why);	/* build-rootdbg.sh */
}

static void
nw_smmu_note(const char *why, bool always)
{
	static uint32_t last_fsr = ~0u, last_syn;
	static uint64_t last_far;
	uint32_t fsr = 0, syn = 0;
	uint64_t far = 0;

	hakios_pcie_dma_fault_record(&fsr, &far, &syn);
	if (!always && fsr == last_fsr && far == last_far && syn == last_syn) {
		return;
	}
	last_fsr = fsr;
	last_far = far;
	last_syn = syn;
	nw_note("nw: smmu (%s): FSR %#x FAR %#llx FSYNR0 %#x%s%s\n", why, fsr, (unsigned long long)far, syn,
	    (fsr & 0xc00001feu) ? " -- A FAULT" : " (no fault)",
	    (fsr & 0xc00001feu) && far >= 0x20000000ULL && far < 0x30000000ULL ? " IN THE RADIO'S RANGE" : "");
	{	/* (12-05) the SMMU's global record too */
		extern void hakios_pcie_smmu_global(uint32_t *gfsr, uint64_t *gfar, uint32_t *syn0, uint32_t *syn1);
		uint32_t g = 0, s0 = 0, s1 = 0;
		uint64_t gf = 0;

		hakios_pcie_smmu_global(&g, &gf, &s0, &s1);
		nw_note("nw: smmu global (%s): sGFSR %#x sGFAR %#llx sGFSYNR0 %#x sGFSYNR1 %#x%s\n", why, g, (unsigned long long)gf, s0, s1,
		    g != 0 ? " -- A GLOBAL FAULT (stream in sGFSYNR1)" : " (none)");
	}
}
uint32_t nw_restarts_seen;      /* the runtime's "the firmware is restarted" lines, for the status line */
/*
 * 2026-11-09: the data path's counts, said in the status line once joined (the first join from Settings got IPv6 by router
 * advertisements but no DHCP lease: is anything going out?). iOS's frames: queued by ios_transmit, handed to the runtime (taken /
 * refused), dropped (not joined, queue full); frames to iOS. nw_join_dump_at: when to write the radio's history once after a join.
 */
static uint32_t nw_tx_queued, nw_tx_taken, nw_tx_refused, nw_tx_notjoined, nw_rx_to_ios;
static int nw_tx_last_refusal;
static uint64_t nw_join_dump_at;
/* tools/mk-ath12k.sh 11h (2026-11-09): WMI payloads kept from a join request on (boot-arg nw_wmidump=0: not), written out with
 * the radio's history 30 s after the join, as "wmi: <id> <len> <words>" lines for a comparison with Android's */
#define NW_WMI_REC (128u << 10)
static char nw_wmi_rec[NW_WMI_REC];
static uint32_t nw_wmi_rec_at, nw_wmi_rec_n;
static bool nw_wmi_rec_on;
/* (2026-11-28, WI-FI REDO) nw_wmidump=2 (part of nw=2): the record kept from each firmware start on -- QMI both ways
 * (mk-ath12k.sh 13b) and WMI -- and written out at SOL falls 2 and 3 and at the first scan that heard networks */
static bool nw_wmi_rec_start;
static unsigned nw_wmi_start_dumps;
static void nw_wmi_rec_dump(void);
static volatile unsigned nw_sol_falls;      /* (fix 2) SOL falls so far, for nw_stop=3/4 */
static volatile bool nw_wmi_dump_asked;      /* (fix) set on the runtime's thread, done by the pin thread */
__attribute__((weak)) unsigned long lx_stack_peak, lx_depth_peak;   /* (the runtime's, when linked: its stack use) */

/*
 * The runtime's last lines, kept here (64 KB ring) and written into the loader's log in one block when the radio has made no progress
 * for 60 s: in an iOS boot the kernel's message buffer is iOS's own and single lines roll out of the loader's ring within seconds, so a
 * stall (2026-11-07: an iOS boot stopped after restart 1, stage 5, error -108) is otherwise seen without its story.
 */
#define NW_HIST 65536
static char nw_hist[NW_HIST];
static uint32_t nw_hist_at;
static bool nw_hist_wrapped;

static uint64_t b_now_ms(void);

/* (12377) nw_bw=1: MHI bandwidth-scale requests looked for (after b_dma_sync) */
static bool nw_bw_on(void);
static void nw_bw_poll(void);
static uint32_t nw_bw_runtime_lines;
static size_t nw_bar_len;               /* BAR0's length, as mapped for the runtime */
static bool nw_mem_uncached;            /* the radio's memory is uncached on our side (nw_uncached) */

static void
nw_hist_add(const char *line)
{
	char stamp[24];

	/* 2026-11-10: each line with the time (ms), so that the lines before an edge of the chip's SOL line can be told apart */
	snprintf(stamp, sizeof(stamp), "[%llu] ", (unsigned long long)b_now_ms());
	for (const char *c = stamp; *c; c++) {
		nw_hist[nw_hist_at] = *c;
		if (++nw_hist_at == NW_HIST) {
			nw_hist_at = 0;
			nw_hist_wrapped = true;
		}
	}
	for (const char *c = line; *c; c++) {
		nw_hist[nw_hist_at] = *c;
		if (++nw_hist_at == NW_HIST) {
			nw_hist_at = 0;
			nw_hist_wrapped = true;
		}
	}
	if (line[0] && line[strlen(line) - 1] != '\n') {
		nw_hist[nw_hist_at] = '\n';
		if (++nw_hist_at == NW_HIST) {
			nw_hist_at = 0;
			nw_hist_wrapped = true;
		}
	}
}

static void
nw_hist_dump(const char *why)
{
	char line[200];
	uint32_t n = 0, start = nw_hist_wrapped ? nw_hist_at : 0, total = nw_hist_wrapped ? NW_HIST : nw_hist_at;

	nw_note("nw: ---- the radio's last lines (%s) ----\n", why);
	for (uint32_t k = 0; k < total; k++) {
		char c = nw_hist[(start + k) % NW_HIST];

		if (c == '\n' || n == sizeof(line) - 2) {
			line[n++] = '\n';
			line[n] = 0;
			loader_log_line(line);
			n = 0;
			if (c == '\n') {
				continue;
			}
		}
		line[n++] = c;
	}
	nw_note("nw: ---- end of the radio's lines ----\n");
}

/* the last `want` lines of the ring, each into the loader's log with a prefix (2026-11-10: at the chip's SOL edges) */
static void
nw_hist_tail(const char *prefix, unsigned want)
{
	char line[200];
	uint32_t total = nw_hist_wrapped ? NW_HIST : nw_hist_at, back = 0, seen = 0, n = 0;

	while (back < total) {
		char c = nw_hist[(nw_hist_at + NW_HIST - 1 - back) % NW_HIST];

		if (c == '\n' && back > 0 && ++seen == want) {
			break;
		}
		back++;
	}
	for (uint32_t k = back; k > 0; k--) {
		char c = nw_hist[(nw_hist_at + NW_HIST - k) % NW_HIST];

		if (c == '\n' || n >= sizeof(line) - 40) {
			line[n] = 0;
			if (n > 0) {
				nw_note("%s%s\n", prefix, line);
			}
			n = 0;
			if (c == '\n') {
				continue;
			}
		}
		line[n++] = c;
	}
	if (n > 0) {
		line[n] = 0;
		nw_note("%s%s\n", prefix, line);
	}
}

static void
nw_note(const char *format, ...)
{
	char line[192];
	va_list list;

	va_start(list, format);
	vsnprintf(line, sizeof(line), format, list);
	va_end(list);
	loader_log_line(line);
}

/*
 * tools/mk-ath12k.sh 11s (2026-11-10): the firmware's own log. Its WMI diag events are kept raw in a ring (records: time in
 * ms u32, length u16, d1 a9, the event's bytes) and the ring's end is written out as hex at a SOL fall and when the stuck
 * detector fires ("nw: dg <offset> <64 bytes>"); work/wifi-scripts/diag-decode.py reads those lines with peach/Data20.msc.
 */
/*
 * 2026-11-11: boot-arg nw_b=1 = the baseline of the join tests in one short word: nw_imps=0 nw_noidleps=1 nw_eapol_eth=1
 * nw_uncached=1 (each still overridden by its own boot-arg). The kernel's command line holds 607 characters
 * (BOOT_LINE_LENGTH 608) and ours is that long: the end of -Extra was cut off silently (nw_noidleps in most runs of
 * 11-11; nw_eapol_eth, nw_imps and nw_noidleps in the runs with nw_diag_bytes).
 */
static uint32_t
nw_base_def(const char *name, uint32_t def)
{
	static const struct { const char *name; uint32_t v; } base[] = {
		{ "nw_imps", 0 }, { "nw_noidleps", 0 /* 2026-11-12: was 1 */ }, { "nw_eapol_eth", 1 }, { "nw_uncached", 1 },
	};
	uint32_t b = 0;

	{	/* (2026-11-28, WI-FI REDO) nw_a=MASK: Android's start-up (cld3 / its ini) as defaults of existing knobs: 1 nw_nwifi=1
		 * (TX_ENCAP native Wi-Fi as cld3, not ath12k's Ethernet offload: TX_ENCAP / RX_DECAP 2 were the commands in flight at
		 * the r8 and r9 deaths), 2 nw_credits=1 (gWmiCreditCount 1), 4 nw_vcmode=5 (gConfigVCmode 5); 8/16/32 are the
		 * runtime's (hakios_dada_wifi_astart, mk-ath12k.sh 13b). Each still overridden by its own boot-arg. */
		static const struct { const char *name; uint32_t bit, v; } abase[] = {
			{ "nw_nwifi", 1, 1 }, { "nw_credits", 2, 1 }, { "nw_vcmode", 4, 5 },
			/* 64: the Xiaomi Pad 8 Pro's ath12k entry for this chip (ref/piano-ath12k "wcn7860 hw2.0", 17cb:110e, Wi-Fi
			 * works there with Android's firmware): internal sleep clock -> nm_modem bits, PERST_NO_PULL | AUX_UC, SAR 30 */
			{ "nw_nmmodem", 64, 1 }, { "nw_features", 64, 0x50 }, { "nw_sar", 64, 30 },
		};
		uint32_t a = 0;

		if (PE_parse_boot_argn("nw_a", &a, sizeof(a)) && a != 0) {
			for (unsigned i = 0; i < sizeof(abase) / sizeof(abase[0]); i++) {
				if ((a & abase[i].bit) && strcmp(name, abase[i].name) == 0) {
					return abase[i].v;
				}
			}
		}
	}
	if (!PE_parse_boot_argn("nw_b", &b, sizeof(b)) || b == 0) {
		return def;
	}
	for (unsigned i = 0; i < sizeof(base) / sizeof(base[0]); i++) {
		if (strcmp(name, base[i].name) == 0) {
			return base[i].v;
		}
	}
	return def;
}
static uint32_t nw_arg_early(const char *name, uint32_t def) { uint32_t v = nw_base_def(name, def); (void)PE_parse_boot_argn(name, &v, sizeof(v)); return v; }
#define NW_DIAG_RING (256u * 1024u)
static uint8_t nw_diag_ring[NW_DIAG_RING];
static volatile uint32_t nw_diag_head, nw_diag_events;
static volatile uint64_t nw_diag_last_ms;       /* when the last diag event came (2026-11-12, the "silent" dump) */
static volatile uint64_t nw_sol_rose_at;
void hakios_dada_wifi_diag(const void *data, uint32_t len);
void hakios_dada_wifi_diag_dump(void);
static void nw_ram_snap(const char *why);	/* (2026-11-12) the dead firmware's memory, for /dev/hakios-nwram */
static void nw_diag_ram_dump(void);	/* (2026-11-12) the firmware's unsent log records, looked for in its host-side pieces */

void
hakios_dada_wifi_diag(const void *data, uint32_t len)
{
	uint32_t ms = (uint32_t)b_now_ms(), h = nw_diag_head;
	uint8_t hdr[8];

	if (len > 2048) {
		len = 2048;
	}
	hdr[0] = (uint8_t)ms; hdr[1] = (uint8_t)(ms >> 8); hdr[2] = (uint8_t)(ms >> 16); hdr[3] = (uint8_t)(ms >> 24);
	hdr[4] = (uint8_t)len; hdr[5] = (uint8_t)(len >> 8); hdr[6] = 0xd1; hdr[7] = 0xa9;
	for (uint32_t i = 0; i < 8; i++) {
		nw_diag_ring[(h + i) % NW_DIAG_RING] = hdr[i];
	}
	for (uint32_t i = 0; i < len; i++) {
		nw_diag_ring[(h + 8 + i) % NW_DIAG_RING] = ((const uint8_t *)data)[i];
	}
	nw_diag_head = h + 8 + len;
	nw_diag_events++;
	nw_diag_last_ms = b_now_ms();
}

static void
nw_diag_dump(const char *why, uint32_t want)
{
	static const char hex[] = "0123456789abcdef";
	static uint32_t dumped_to;
	uint32_t h = nw_diag_head, n = h < want ? h : want;

	if (h - dumped_to < n) {
		n = h - dumped_to;      /* only what no dump has shown yet */
	}
	nw_note("nw: diag: %s at [%llu]: %u events, %u bytes in all; %u bytes follow from offset %u\n", why,
	    (unsigned long long)b_now_ms(), nw_diag_events, h, n, h - n);
	for (uint32_t off = h - n; off < h; off += 64) {
		char line[132];
		uint32_t k = h - off < 64 ? h - off : 64;

		for (uint32_t i = 0; i < k; i++) {
			uint8_t b = nw_diag_ring[(off + i) % NW_DIAG_RING];

			line[2 * i] = hex[b >> 4];
			line[2 * i + 1] = hex[b & 15];
		}
		line[2 * k] = 0;
		nw_note("nw: dg %08x %s\n", off, line);
	}
	dumped_to = h;
}

void
hakios_dada_wifi_diag_dump(void)
{
	nw_diag_dump("stuck", nw_arg_early("nw_diag_bytes", 12288));
}

/* ---- the board's calls ------------------------------------------------------------------------------- */

static uint64_t
b_now_ms(void)
{
	uint64_t ns;

	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	return ns / 1000000ULL;
}

static void
b_sleep_ms(unsigned int ms)
{
	delay_for_interval(ms ? ms : 1, NSEC_PER_MSEC);
}

static void
b_poll(void)
{
}

static bool has(const char *hay, const char *needle);
static bool radio_ready(void);

/*
 * 2026-11-10: the chip's sideband lines watched every millisecond on a thread of their own (the runtime's thread can sit in a WMI
 * wait for seconds), and its PCIe WAKE# answered as Android's cnss2 does (cnss_pci_event_cb, MSM_PCIE_EVENT_WAKEUP: the host
 * resumes the link and votes the device awake). The firmware's processor halts at heavy moments with the link up and MHI in M0,
 * deaf to RDDM and SOL; every host setting tried (rails, sleep clock, cache, SMMU) changed nothing -- a request of the chip's
 * that nobody answers is what is left. Pins (popsicle.dts, hakios.pcie.c): WAKE# 104 (open drain, low = asserted), CLKREQ# 103,
 * SW_CTRL 18 and SW_CTRL_WL_CX 19 (the chip's power state out; Android's mpm_wake_set_gpios), dev SOL 205.
 * boot-arg nw_wake: 0 watch only; 1 (default) WAKE# answered (the MHI device-wake doorbell and the SOC wake register, then a
 * configuration read that brings the link to L0); 2 as 1, and the same answer once at a hang. nw_socwake=0: no SOC wake write.
 */
extern uint32_t hakios_pcie_gpio_cfg(unsigned pin);
extern void hakios_pcie_gpio_input_pullup(unsigned pin);
#define NW_PINS 5
static const unsigned nw_pin_no[NW_PINS] = { 104, 103, 18, 19, PIN_DEV_SOL };
static const char *const nw_pin_name[NW_PINS] = { "wake#", "clkreq#", "sw_ctrl", "sw_ctrl_cx", "dev_sol" };
static volatile uint8_t *nw_pin_bar;            /* BAR0, set before the runtime starts */
static volatile uint32_t nw_pins_now = 0xffffffffu;
static uint32_t nw_pin_changes[NW_PINS], nw_wake_asserts, nw_wake_answers;
static struct {
	uint64_t ms;
	uint32_t pins;
} nw_pin_ring[64];
static uint32_t nw_pin_ring_n;

static uint32_t
nw_pins_read(void)
{
	uint32_t m = 0;

	for (unsigned k = 0; k < NW_PINS; k++) {
		m |= (uint32_t)(hakios_pcie_gpio_get(nw_pin_no[k]) & 1) << k;
	}
	return m;
}

static void
nw_pins_text(uint32_t m, char *b, size_t n)
{
	b[0] = 0;
	for (unsigned k = 0; k < NW_PINS; k++) {
		size_t l = strlen(b);

		snprintf(b + l, n - l, "%s%s %u", k ? ", " : "", nw_pin_name[k], (m >> k) & 1);
	}
}

/* the answer to WAKE#: what cnss2's resume path does for a link that is up -- the device voted awake, the link out of L1 */
static void
nw_wake_answer(const char *why)
{
	uint32_t socwake = 1, chdb, before, after;

	extern bool hakios_pcie_link_ready(void);

	if (nw_pin_bar == NULL) {
		return;
	}
	static unsigned skipped;

	if (!hakios_pcie_link_ready()) {
		if (++skipped > 10) {
			return;
		}
		nw_note("nw: wake: %s: not answered (the link is down or the radio is in a power cycle)\n", why);
		return;
	}
	(void)PE_parse_boot_argn("nw_socwake", &socwake, sizeof(socwake));
	before = *(volatile uint32_t *)(nw_pin_bar + 0x48);             /* MHI status */
	chdb = *(volatile uint32_t *)(nw_pin_bar + 0x18);               /* MHI CHDBOFF: the doorbells; the wake one is channel 127's */
	if (chdb != 0 && chdb != 0xffffffffu && chdb + 127 * 8 + 8 <= 0x80000) {
		*(volatile uint32_t *)(nw_pin_bar + chdb + 127 * 8 + 4) = 0;
		*(volatile uint32_t *)(nw_pin_bar + chdb + 127 * 8) = 1;
	}
	if (socwake) {
		*(volatile uint32_t *)(nw_pin_bar + 0x3004) = 1;        /* PCIE_SOC_WAKE_PCIE_LOCAL_REG (ath12k's force_wake) */
	}
	(void)hakios_pcie_config_read(0, 4);                            /* a host access: the link to L0 */
	after = *(volatile uint32_t *)(nw_pin_bar + 0x48);
	if (++nw_wake_answers > 30) {
		return;                 /* counted; the first 30 told */
	}
	nw_note("nw: wake: %s: answered (device wake, %s): mhi status %#x -> %#x; pins now %#x\n", why,
	    socwake ? "SOC wake" : "no SOC wake", before, after, nw_pins_read());
}

static void
nw_pins_dump(const char *why)
{
	char t[160];
	uint32_t n = nw_pin_ring_n, first = n > 64 ? n - 64 : 0;
	uint64_t now = b_now_ms();

	nw_pins_text(nw_pins_read(), t, sizeof(t));
	nw_note("nw: pins %s: %s; changes wake# %u clkreq# %u sw_ctrl %u sw_ctrl_cx %u dev_sol %u; WAKE# asserted %u, answered %u\n",
	    why, t, nw_pin_changes[0], nw_pin_changes[1], nw_pin_changes[2], nw_pin_changes[3], nw_pin_changes[4], nw_wake_asserts,
	    nw_wake_answers);
	for (uint32_t i = first; i < n; i++) {
		if (now - nw_pin_ring[i % 64].ms > 30000) {
			continue;               /* the last 30 s only */
		}
		nw_pins_text(nw_pin_ring[i % 64].pins, t, sizeof(t));
		nw_note("nw: pins   -%llu ms: %s\n", (unsigned long long)(now - nw_pin_ring[i % 64].ms), t);
	}
}

/* (2026-11-12) the PCIe link watched: the last 96 changes of (up, state, speed), written out at a SOL fall */
extern bool hakios_pcie_link_words(uint32_t *elbi_status, uint32_t *link_control_status);
static struct { uint64_t ms; uint32_t elbi, lcs; } nw_link_ring[96];
static uint32_t nw_link_ring_n, nw_link_key = 0xffffffffu;

static void
nw_link_watch(void)
{
	uint32_t e = 0, l = 0, key;

	if (!hakios_pcie_link_words(&e, &l)) {
		return;
	}
	key = (e & 0x3f400u) | ((l >> 16) & 0xfu) << 20;	/* link up [10], state [17:12]; the speed of link status [19:16] */
	if (key != nw_link_key) {
		nw_link_key = key;
		nw_link_ring[nw_link_ring_n % 96].ms = b_now_ms();
		nw_link_ring[nw_link_ring_n % 96].elbi = e;
		nw_link_ring[nw_link_ring_n % 96].lcs = l;
		nw_link_ring_n++;
		if (nw_bw_on() && nw_link_ring_n <= 64) {      /* (12377, nw_bw) the link's changes as they come: Gen and width */
			nw_note("nw: bw: link [%llu]: %s, state %u, Gen %u x%u (change %u)\n", (unsigned long long)b_now_ms(),
			    (e & 0x400) ? "up" : "DOWN", (e >> 12) & 0x3f, (l >> 16) & 0xf, (l >> 20) & 0x3f, nw_link_ring_n);
		}
	}
}

static void
nw_link_dump(void)
{
	uint32_t n = nw_link_ring_n < 96 ? nw_link_ring_n : 96, e = 0, l = 0;

	nw_note("nw: link: %u change(s) of the PCIe link's state in all; the last %u:\n", nw_link_ring_n, n);
	for (uint32_t i = nw_link_ring_n - n; i != nw_link_ring_n; i++) {
		uint32_t s = nw_link_ring[i % 96].elbi, c = nw_link_ring[i % 96].lcs;

		nw_note("nw: link- [%llu] ELBI %#x (%s, state %u), link control/status %#x (Gen %u)\n",
		    (unsigned long long)nw_link_ring[i % 96].ms, s, (s & 0x400) ? "UP" : "down", (s >> 12) & 0x3f, c, (c >> 16) & 0xf);
	}
	if (hakios_pcie_link_words(&e, &l)) {
		nw_note("nw: link: now [%llu] ELBI %#x (%s, state %u), link control/status %#x (Gen %u)\n", (unsigned long long)b_now_ms(),
		    e, (e & 0x400) ? "UP" : "down", (e >> 12) & 0x3f, l, (l >> 16) & 0xf);
	}
	{	/* work/wifi-scripts/add-aspm-android.py: the controller's power-management words, live */
		extern bool hakios_pcie_pm_words(uint32_t w[9]);
		uint32_t w[9];

		if (hakios_pcie_pm_words(w)) {
			nw_note("nw: link: PARF PM_STTS %#x %#x; counters L0s %#x L1 %#x L1.1 %#x L1.2 %#x; CLKREQ override %#x; pin 103 %#x level %u\n",
			    w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7], w[8]);
		}
	}
	{	/* work/wifi-scripts/add-aspm-readout.py: what hakios.pcie.c did for boot-arg pcie_aspm */
		extern const char *hakios_pcie_aspm_text(void);
		const char *t = hakios_pcie_aspm_text();

		while (*t != 0) {
			char piece[164];
			uint32_t k = 0;

			while (*t != 0 && *t != '\n' && k < 160) {
				piece[k++] = *t++;
			}
			piece[k] = 0;
			if (*t == '\n') {
				t++;
			}
			nw_note("nw: %s\n", piece);
		}
	}
}

/*
 * ---- (popsicle 2026-11-27, Wi-Fi agent) nw_bw=4: the chip's BW_REQ ANSWERED AS ANDROID -- the link moved, then acknowledged --
 *
 * Android's cnss2 (logs/android-ipc-cnss.txt) moves the PCIe link at each of this chip's requests: Gen 1 x1 50 ms into the
 * calibration run, Gen 1 x1 again ~0.74 s after mission mode's QMI came up (14.13 -> 14.87 s; our failed starts die 565-710 ms
 * after SOL rose, at the first vdev/scan), Gen 2 x1 at 19.9 s; its probe-time link was Gen 3 x2. It changes the link first
 * (msm_pcie_set_link_bandwidth) and only then writes the result to doorbell 126 ((status << 8) | sequence: 0 done, 0xf refused).
 * Linux 7.0's MHI never enables the capability, so our chip never asked (r8: "0 BW_REQ seen") -- its own fallback for the PCIe
 * during calibration (wal_paprd_pcie_control, only in OUR firmware logs; Android's have spm_pcie_gen_lane instead) is the lead,
 * and in r8 the link was found x1 (it trained x2) at the death. The runtime's step 12g (mhi-src/init.c: capability 3 enabled,
 * event ring 0; mhi-src/main.c: nw_bw >= 4 hands each request here) -- this pin thread makes the change (board/pcie.c
 * hakios_pcie_set_link) within 10 ms and answers. nw_bw=2: answered "done" with no change; 3: refused (12g as wifi-2 wrote it).
 */
void hakios_dada_wifi_bw_req(uint32_t speed, uint32_t width, uint32_t seq, volatile void *doorbell);
extern int hakios_pcie_set_link(uint32_t speed, uint32_t width, uint32_t *status_out);
extern bool hakios_pcie_link_ready(void);
static volatile uint32_t nw_bwq_pending, nw_bwq_lost;
static uint32_t nw_bwq_speed, nw_bwq_width, nw_bwq_seq;
static volatile uint32_t *nw_bwq_doorbell;

void
hakios_dada_wifi_bw_req(uint32_t speed, uint32_t width, uint32_t seq, volatile void *doorbell)
{
	if (nw_bwq_pending) {
		nw_bwq_lost++;          /* a newer request replaces one not yet served (Android's work item takes the last too) */
	}
	nw_bwq_speed = speed;
	nw_bwq_width = width;
	nw_bwq_seq = seq;
	nw_bwq_doorbell = (volatile uint32_t *)doorbell;
	__asm__ volatile ("dmb ish" ::: "memory");
	nw_bwq_pending = 1;
}

static void
nw_bw_service(void)
{
	uint32_t speed, width, seq, status = 0, word;
	volatile uint32_t *doorbell;
	uint64_t t0, since;
	int r;

	if (!nw_bwq_pending) {
		return;
	}
	__asm__ volatile ("dmb ish" ::: "memory");
	speed = nw_bwq_speed;
	width = nw_bwq_width;
	seq = nw_bwq_seq;
	doorbell = nw_bwq_doorbell;
	nw_bwq_pending = 0;
	since = nw_sol_rose_at != 0 ? b_now_ms() - nw_sol_rose_at : 0;
	t0 = b_now_ms();
	r = hakios_pcie_set_link(speed, width, &status);
	word = (r == 0 ? 0u : 0xfu) << 8 | (seq & 0xff);
	if (doorbell != NULL && hakios_pcie_link_ready()) {
		*doorbell = word;
		__asm__ volatile ("dsb sy" ::: "memory");
	}
	nw_note("nw: bw: BW_REQ seq %u, Gen %u x%u asked (%llu ms after SOL rose): %s in %llu ms, link control/status %#x (Gen %u x%u), "
	    "answered %#x%s\n", seq, speed, width, since, r == 0 ? "MADE" : "NOT MADE", b_now_ms() - t0, status, (status >> 16) & 0xf,
	    (status >> 20) & 0x3f, word, nw_bwq_lost ? " (an earlier one was replaced)" : "");
}

static void
nw_pin_thread(void *arg, wait_result_t w)
{
	uint32_t mode = 1, live = 0, last;
	char t[160];

	(void)arg;
	(void)w;
	(void)PE_parse_boot_argn("nw_wake", &mode, sizeof(mode));
	nw_note("nw: pins: configurations wake# %#x clkreq# %#x sw_ctrl %#x sw_ctrl_cx %#x dev_sol %#x (nw_wake=%u)\n",
	    hakios_pcie_gpio_cfg(104), hakios_pcie_gpio_cfg(103), hakios_pcie_gpio_cfg(18), hakios_pcie_gpio_cfg(19),
	    hakios_pcie_gpio_cfg(PIN_DEV_SOL), mode);
	if ((hakios_pcie_gpio_cfg(104) & (1u << 9)) == 0) {
		hakios_pcie_gpio_input_pullup(104);     /* never on a pin something drives */
	}
	delay_for_interval(1, NSEC_PER_MSEC);
	last = nw_pins_read();
	nw_pins_now = last;
	nw_pins_text(last, t, sizeof(t));
	nw_note("nw: pins at start: %s (wake# now %#x)\n", t, hakios_pcie_gpio_cfg(104));
	for (;;) {
		uint32_t m = nw_pins_read();

		nw_link_watch();
		nw_bw_poll();            /* (12377) nw_bw=1: every 10 ms */
		nw_bw_service();         /* (2026-11-27) nw_bw=4: a BW_REQ the runtime handed over, made and answered */
		{	/* 11s: boot-arg nw_diag_at=N: the firmware's log written out once, N ms after each rise of SOL */
			static uint32_t at = 0xffffffffu;

			if (at == 0xffffffffu) {
				at = nw_arg_early("nw_diag_at", 0);
			}
			if (at != 0 && nw_sol_rose_at != 0 && (m & 16) && b_now_ms() - nw_sol_rose_at >= at) {
				nw_sol_rose_at = 0;
				nw_diag_dump("timed", nw_arg_early("nw_diag_bytes", 12288));
			}
		}

		if (nw_wmi_dump_asked) {        /* (WI-FI REDO fix) the scan callback's request */
			nw_wmi_dump_asked = false;
			if (nw_wmi_rec_on) {
				nw_wmi_start_dumps++;
				nw_note("nw: runtime stack peak %lu bytes (of a 16 KB kernel stack), pump depth peak %lu\n", lx_stack_peak, lx_depth_peak);
				nw_wmi_rec_dump();
			}
		}
		if (m != last) {
			uint32_t d = m ^ last;

			for (unsigned k = 0; k < NW_PINS; k++) {
				if (d & (1u << k)) {
					nw_pin_changes[k]++;
				}
			}
			nw_pin_ring[nw_pin_ring_n % 64].ms = b_now_ms();
			nw_pin_ring[nw_pin_ring_n % 64].pins = m;
			nw_pin_ring_n++;
			if (live < 60) {        /* the first changes as they come; then only counts and the ring at a hang */
				live++;
				nw_pins_text(m, t, sizeof(t));
				nw_note("nw: pins changed (%u): %s\n", live, t);
			}
			/*
			 * 2026-11-10: dev SOL is high while the firmware runs (a good start ends with it high; every hang so far began with
			 * it falling, WAKE# 8 ms after). At a fall: how long it was up, and the driver's last lines before it.
			 */
			{
				static uint64_t rose_at;
				static unsigned falls;

				if ((d & 16) && (m & 16)) {
					rose_at = b_now_ms();
					nw_sol_rose_at = rose_at;
					if (nw_arg_early("nw_wmidump", 1) >= 2 && !nw_wmi_rec_on && nw_wmi_start_dumps < 3) {   /* WI-FI REDO */
						nw_wmi_rec_at = 0;
						nw_wmi_rec_n = 0;
						nw_wmi_rec_start = true;
						nw_wmi_rec_on = true;
					}
				} else if ((d & 16) && (m & 16) == 0 && falls++ < 8) {
					nw_sol_falls = falls;
					nw_note("nw: SOL fell (%u) at [%llu]: the firmware is down, %llu ms after SOL rose (at [%llu]); the driver's "
					    "last lines:\n", falls, (unsigned long long)b_now_ms(), (unsigned long long)(b_now_ms() - rose_at),
					    (unsigned long long)rose_at);
					nw_hist_tail("nw: sol-  ", falls <= 2 ? (nw_arg_early("nw_soltail", 90)) : 30);
					/* 2026-11-11: fall (1) is the normal end of the calibration run, ~860 ms before the mission start: a large
					 * nw_diag_bytes dump right there went with 4 of 4 failed starts -> the large size only from fall (2) on */
					nw_diag_dump("SOL fell", falls <= 1 ? 12288 : nw_arg_early("nw_diag_bytes", 12288));
					if (falls >= 2) {
						nw_smmu_note("SOL fell", true);
						/* nw_aer_note("SOL fell", true); -- 12-05: removed, a config read across a dropping link reset the phone */
						nw_link_dump();
						nw_diag_ram_dump();
						nw_ram_snap("SOL fell");
						nw_note("nw: runtime stack peak %lu bytes (of a 16 KB kernel stack), pump depth peak %lu\n", lx_stack_peak, lx_depth_peak);
						if (nw_wmi_rec_start && nw_wmi_rec_on && falls <= 3) {    /* WI-FI REDO: the start-up's commands */
							nw_wmi_start_dumps++;
							nw_wmi_rec_dump();
						}
					}
				}
			}
			if ((d & 1) && (m & 1) == 0) {
				nw_wake_asserts++;
				if (mode >= 1) {
					nw_wake_answer("WAKE# asserted");
				}
			}
			last = m;
			nw_pins_now = m;
		}
		delay_for_interval(1, NSEC_PER_MSEC);
	}
}

static void
b_log(int level, const char *line)
{
	static unsigned rddm_lines;

	(void)level;
	/* the chip in RDDM is told so by every poll: a few lines of it, not the log's whole ring */
	if ((has(line, "consecutive RDDM") || has(line, "MHI_CB_EE_RDDM")) && rddm_lines++ > 4) {
		return;
	}
	/*
	 * ... and any text that comes again and again (the chip's "System error detected" every 2 ms, in turns with a second line, which a
	 * check against the last line alone does not catch): the first 6 of each, then one in 2000 with its count. By hash of the text.
	 */
	{
		static struct {
			uint32_t hash;
			uint32_t count;
		} seen[1024];
		uint32_t h = 5381;
		unsigned slot;

		for (const char *q = line; *q; q++) {
			h = h * 33 + (uint8_t)*q;
		}
		h |= 1;
		slot = (h >> 3) & 1023;          /* (direct-mapped: a different text with the same slot starts the count again) */
		if (seen[slot].hash != h) {
			seen[slot].hash = h;
			seen[slot].count = 0;
		}
		seen[slot].count++;
		if (seen[slot].count > 6) {
			if (seen[slot].count % 2000 == 0) {
				NW_RUNTIME_SAY("nw: (the line below %u times)\n", seen[slot].count);
			} else {
				return;
			}
		}
	}
	NW_RUNTIME_SAY("nw: %s%s", line, (line[0] && line[strlen(line) - 1] == '\n') ? "" : "\n");
	nw_hist_add(line);
	if (has(line, "BW_REQ")) {       /* (12377, nw_bw) the runtime took a bandwidth request: said at once */
		nw_bw_runtime_lines++;
		if (nw_bw_on() && nw_bw_runtime_lines <= 64) {
			nw_note("nw: bw: the runtime at [%llu]: %s%s", (unsigned long long)b_now_ms(), line,
			    (line[0] && line[strlen(line) - 1] == '\n') ? "" : "\n");
		}
	}
	/*
	 * the few lines that tell how the radio is doing, also into the loader's log as they are written: in an iOS boot the kernel's
	 * message buffer is iOS's own logging within a minute and these were gone from it (2026-11-07)
	 */
	{	/* (2026-11-25) the steps of a join and 13a's values to the loader's log */
		static unsigned steps;

		if (steps < 60 && (has(line, "13a:") || has(line, "wifi: connect") || has(line, "wifi: associated") ||
		    has(line, "wifi: handshake message") || has(line, "wifi: keys installed") || has(line, "access point ended"))) {
			steps++;
			nw_note("nw: step [%llu]: %s%s", (unsigned long long)b_now_ms(), line, line[strlen(line) - 1] == '\n' ? "" : "\n");
		}
	}
	{	/* (2026-12-06, build-gen2.sh) boot-arg nw_gen2at=1/2: the link to Gen 2 x1 at "keys installed" / "connected",
		 * as Android's firmware asks (SPM_MOD_MCS -> spm_pcie_gen_lane G1 -> G2) right after the peer is authorized */
		uint32_t at = 0, gen = 2;

		PE_parse_boot_argn("nw_gen2at", &at, sizeof(at));
		PE_parse_boot_argn("nw_gen2speed", &gen, sizeof(gen));
		if ((at == 1 && has(line, "wifi: keys installed")) || (at == 2 && has(line, "wifi: connected"))) {
			nw_note("nw: gen2: link to Gen %u x1 asked at [%llu] (nw_gen2at=%u)\n", gen, (unsigned long long)b_now_ms(), at);
			hakios_dada_wifi_bw_req(gen, 1, 0xee, NULL);
		}
	}
	if (has(line, "firmware is restarted")) {
		extern uint32_t nw_restarts_seen;

		nw_restarts_seen++;
	}
	/*
	 * at a hang (2026-11-07): the receive side too -- the RX refill ring's free slots and the REO rings' backlog, DMA errors -- next
	 * to the CE/WMI rings the runtime prints itself (those were fine at every hang: 62/64 WMI event buffers left)
	 */
	if (has(line, "stuck: wmi credits")) {
		static char state[400];

		if (nw_runtime_present()) {
			nw_wifi_rx_state(state, sizeof(state));
			nw_note("nw: at the hang: rx %s\n", state);
		}
		if (nw_runtime_present()) {
			nw_wifi_ring_state(state, sizeof(state));
			nw_note("nw: at the hang: rings %s\n", state);
		}
		{
			/* 2026-11-10: a DMA access of the radio's that our SMMU refused can stall the chip's bus (a processor halted, deaf) */
			uint32_t fsr = 0;
			uint64_t far = 0;

			hakios_pcie_dma_faults(&fsr, &far);
			nw_note("nw: at the hang: smmu fault status %#x, address %#llx\n", fsr, far);
		}
		{
			/* 2026-11-10: what the chip's sideband lines did before the hang; nw_wake=2: the wake answer once more */
			static unsigned hangs;
			uint32_t mode = 1;

			(void)PE_parse_boot_argn("nw_wake", &mode, sizeof(mode));
			if (hangs++ < 4) {
				nw_pins_dump("at the hang");
				if (mode >= 2) {
					nw_wake_answer("at the hang");
				}
			}
		}
	}
	/* 2026-11-10: the first wedge's own lines (CE rings, MHI, PCI/AER, firmware memory check, tools/mk-ath12k.sh 11n "dump:") */
	if (nw_restarts_seen == 0 && (has(line, "stuck: ") || has(line, "dump: "))) {
		nw_note("nw: %s%s", line, (line[0] && line[strlen(line) - 1] == '\n') ? "" : "\n");
	} else if (has(line, "scan done") || has(line, "firmware is restarted") || has(line, "restart: start failed") ||
	    has(line, "interface is up again") || has(line, "power cycle FAILED")) {
		nw_note("nw: %s%s", line, (line[0] && line[strlen(line) - 1] == '\n') ? "" : "\n");
	}
}

static void
b_halt(void)
{
	say("the runtime halted\n");
	for (;;) {
		delay_for_interval(1000, NSEC_PER_MSEC);
	}
}

/* the runtime frees without a size: it is kept in front of what it was given */
static void *
b_alloc(size_t n)
{
	uint64_t *p = kalloc_data(n + 16, Z_WAITOK | Z_ZERO);

	if (p == NULL) {
		return NULL;
	}
	p[0] = n + 16;
	return p + 2;
}

static void
b_free(void *q)
{
	uint64_t *p;

	if (q == NULL) {
		return;
	}
	p = (uint64_t *)q - 2;
	kfree_data(p, (vm_size_t)p[0]);
}

/*
 * 2026-11-09: the radio's memory UNCACHED on the processor's side (boot-arg nw_uncached, default 1; 0 = cached as before).
 * The tree calls PCIe 0 dma-coherent, but in practice the radio does not see the processors' caches (its SBL arrived as ~6 KB
 * then zeros until it was cleaned to memory, 2026-10-31), and b_dma_sync is a barrier only: the rings and buffers were cached,
 * cleaned once when handed out. A ring entry or a pointer the processor had once read stayed in its cache: the host stopped
 * seeing what the firmware wrote, the firmware what the host wrote -- "the firmware is stuck" at a random moment, the sooner the
 * more traffic (scans; the first start about half the time; all data within seconds of a join, 2026-11-09 19:19, while WMI
 * still came through). Normal non-cacheable (VM_WIMG_WCOMB): both sides see memory; unaligned accesses still allowed.
 */
extern uint64_t kvtophys(vm_offset_t va);
extern void pmap_set_cache_attributes(ppnum_t pn, unsigned int cacheattr);
#ifndef VM_WIMG_WCOMB
#define VM_WIMG_WCOMB   0x6     /* osfmk/arm/memory_types.h: VM_MEM_NOT_CACHEABLE | VM_MEM_COHERENT = normal non-cacheable */
#endif

static void
nw_uncache(vm_offset_t va, size_t n)
{
	static int want = -1;

	if (want < 0) {
		uint32_t v = nw_base_def("nw_uncached", 0);     /* default 0 since 11-09 19:50; 1 with nw_b=1 (11-11) */

		PE_parse_boot_argn("nw_uncached", &v, sizeof(v));
		want = v != 0;
		nw_mem_uncached = want;
		say("the radio's memory is %s on the processor's side (nw_uncached=%u)\n", want ? "UNCACHED" : "cached", v);
	}
	if (!want) {
		return;
	}
	for (vm_offset_t a = trunc_page(va); a < va + n; a += PAGE_SIZE) {
		uint64_t pa = kvtophys(a);
		ppnum_t pn = (ppnum_t)(pa >> PAGE_SHIFT);

		if (pn != 0) {
			pmap_set_cache_attributes(pn, VM_WIMG_WCOMB);
		}
	}
	__asm__ volatile ("dsb sy" ::: "memory");
}

/*
 * The IOVA allocator of hakios.pcie.c never gives back: every piece handed out is recorded (the runtime frees by pointer, with
 * no size, and maps buffers it got from dma_alloc by their address), and a freed piece is kept to be handed out again.
 */
#define LIVE 1024
static struct {
	size_t n;
	char *p;
	uint64_t bus;
	bool free;
} live[LIVE];

/*
 * Small buffers (up to 8 KB: the receive and transmit buffers, the QMI messages) come from chunks of 1 MB, each for one size
 * class, mapped once for the radio; at a page each they would have used up the radio's view (and this table) at the first
 * hundreds. A freed one goes on its class's list and is handed out again.
 */
#define SMALL_MAX       8192
#define CLASSES         7                       /* 128, 256, 512, 1024, 2048, 4096, 8192 */
#define CHUNK_BYTES     (1u << 20)
#define CHUNKS          64
static struct {
	char *base;
	uint64_t bus;
	int cls;
	size_t used;
} chunks[CHUNKS];
static int chunk_current[CLASSES] = { -1, -1, -1, -1, -1, -1, -1 };
static void *small_free[CLASSES];
/* (2026-12-05) boot-arg nw_quarantine=N: freed small buffers wait behind the next N frees before reuse (b_dma_free) */
#define QUAR_MAX 1024
static void *quar[QUAR_MAX];
static unsigned quar_head, quar_n;
static int quar_max = -1;
static uint32_t nw_arg(const char *name, uint32_t def);

static int
chunk_of(const void *p)
{
	for (int i = 0; i < CHUNKS; i++) {
		if (chunks[i].base != NULL && (const char *)p >= chunks[i].base && (const char *)p < chunks[i].base + CHUNK_BYTES) {
			return i;
		}
	}
	return -1;
}

static void *
small_alloc(size_t n, uint64_t *bus)
{
	int cls = 0;
	size_t size = 128;
	char *p;
	int c;

	while (size < n) {
		size <<= 1;
		cls++;
	}
	if ((p = small_free[cls]) != NULL) {
		small_free[cls] = *(void **)p;
	} else {
		c = chunk_current[cls];
		if (c < 0 || chunks[c].used + size > CHUNK_BYTES) {
			vm_offset_t va = 0;
			int slot = -1;

			for (int i = 0; i < CHUNKS && slot < 0; i++) {
				if (chunks[i].base == NULL) {
					slot = i;
				}
			}
			if (slot < 0 || kmem_alloc(kernel_map, &va, CHUNK_BYTES, KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
				say("no chunk for small DMA buffers\n");
				return NULL;
			}
			hakios_dcache_to_memory((const void *)va, CHUNK_BYTES);
			nw_uncache(va, CHUNK_BYTES);
			chunks[slot].bus = hakios_pcie_dma_map(va, CHUNK_BYTES);
			if (chunks[slot].bus == 0) {
				say("no room in the radio's view for a chunk of small buffers\n");
				return NULL;
			}
			chunks[slot].base = (char *)va;
			chunks[slot].cls = cls;
			chunks[slot].used = 0;
			chunk_current[cls] = c = slot;
		}
		p = chunks[c].base + chunks[c].used;
		chunks[c].used += size;
	}
	c = chunk_of(p);
	bzero(p, size);
	hakios_dcache_to_memory(p, size);
	*bus = chunks[c].bus + (uint64_t)(p - chunks[c].base);
	return p;
}

/*
 * The IOVA allocator of hakios.pcie.c never gives back: every large piece handed out is recorded (the runtime frees by pointer,
 * with no size, and maps buffers it got from dma_alloc by their address), and a freed piece is kept to be handed out again.
 */
static void *
b_dma_alloc(size_t n, uint64_t *bus)
{
	vm_offset_t va = 0;
	int slot = -1;

	if (n <= SMALL_MAX) {
		return small_alloc(n ? n : 1, bus);
	}
	n = round_page(n);
	for (int i = 0; i < LIVE; i++) {
		if (live[i].p != NULL && live[i].free && live[i].n == n) {
			live[i].free = false;
			*bus = live[i].bus;
			bzero(live[i].p, n);
			hakios_dcache_to_memory(live[i].p, n);
			return live[i].p;
		}
		if (live[i].p == NULL && slot < 0) {
			slot = i;
		}
	}
	if (slot < 0) {
		say("too many DMA pieces\n");
		return NULL;
	}
	if (kmem_alloc(kernel_map, &va, n, KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		say("no %lu bytes for DMA\n", (unsigned long)n);
		return NULL;
	}
	hakios_dcache_to_memory((const void *)va, n);
	nw_uncache(va, n);
	*bus = hakios_pcie_dma_map(va, n);
	if (*bus == 0) {
		say("no room in the radio's view for %lu more bytes\n", (unsigned long)n);
		return NULL;
	}
	live[slot].n = n;
	live[slot].p = (char *)va;
	live[slot].bus = *bus;
	live[slot].free = false;
	return (void *)va;
}

static void
b_dma_free(size_t n, void *p, uint64_t bus)
{
	int c = chunk_of(p);

	(void)n; (void)bus;
	if (c >= 0) {
		if (quar_max < 0) {
			quar_max = (int)nw_arg("nw_quarantine", 0);
			if (quar_max > QUAR_MAX) {
				quar_max = QUAR_MAX;
			}
		}
		if (quar_max > 0) {
			if (quar_n < (unsigned)quar_max) {
				quar[(quar_head + quar_n) % (unsigned)quar_max] = p;
				quar_n++;
				return;
			}
			{
				void *old = quar[quar_head];

				quar[quar_head] = p;
				quar_head = (quar_head + 1) % (unsigned)quar_max;
				p = old;
				c = chunk_of(p);
			}
		}
		*(void **)p = small_free[chunks[c].cls];
		small_free[chunks[c].cls] = p;
		return;
	}
	for (int i = 0; i < LIVE; i++) {
		if (live[i].p == p) {
			live[i].free = true;
			return;
		}
	}
}

/* memory that came from dma_alloc lies in the window; anything else the runtime copies into a piece that does */
static uint64_t
b_dma_map(void *p, size_t n, int dir)
{
	int c = chunk_of(p);

	(void)dir;
	if (c >= 0) {
		return (char *)p + n <= chunks[c].base + CHUNK_BYTES ? chunks[c].bus + (uint64_t)((char *)p - chunks[c].base) : 0;
	}
	for (int i = 0; i < LIVE; i++) {
		if (live[i].p != NULL && !live[i].free && (char *)p >= live[i].p && (char *)p + n <= live[i].p + live[i].n) {
			return live[i].bus + (uint64_t)((char *)p - live[i].p);
		}
	}
	return 0;
}

/*
 * (wifi-2) boot-arg nw_rxd=N (nw=1: 16): the first N received data buffers' descriptors as the radio wrote them. The runtime tells
 * the radio where in a buffer each of its records goes (HTT's ring selection: ath12k's hal_rx_desc_qcc2072 -- msdu_end at 0,
 * mpdu_start at 0x8c, the packet header's at 0x108, the packet at 0x184) and the radio writes each with a header word that holds
 * its tag (bits 9:1) and its TRUE length (bits 25:10). A layout that is not the chip's own made another ath12k port's firmware
 * die ~2 s after AUTHORIZE (WCN7850 under OpenBSD, May 2026: a padding of 80 bytes for 8) -- the same time and place as ours.
 * Good: tags 197 (msdu_end), 194 (mpdu_start), msdu_end's length <= 0x88 and mpdu_start's <= 0x78. The runtime hands every
 * buffer it takes to dma_sync (its dma_unmap_single); the control path's buffers are told by their first tag and left out.
 */
static const uint8_t *nw_bus_to_va(uint64_t bus, uint64_t n);
static uint32_t nw_arg_early(const char *name, uint32_t def);
static uint32_t nw_rxd_left = ~0u, nw_rxd_seen, nw_rxd_odd;

static void
nw_rxd(uint64_t bus, size_t n)
{
	const uint8_t *va;
	uint32_t w0, w1, w2, len0;

	if (nw_rxd_left == ~0u) {
		nw_rxd_left = nw_arg_early("nw_rxd", 0);
	}
	if (nw_rxd_left == 0 || n < 1024 || n > 4096 || (va = nw_bus_to_va(bus, 0x190)) == NULL) {
		return;
	}
	w0 = *(const volatile uint32_t *)(const void *)va;
	len0 = (w0 >> 10) & 0xffff;
	if (((w0 >> 1) & 0x1ff) != 197) {
		if (nw_rxd_odd++ < 4) {
			nw_note("nw: rxd: a buffer of %lu bytes that does not begin with msdu_end: %#x (tag %u, length %u)\n", (unsigned long)n,
			    w0, (w0 >> 1) & 0x1ff, len0);
		}
		return;
	}
	nw_rxd_left--;
	w1 = *(const volatile uint32_t *)(const void *)(va + 0x8c);
	w2 = *(const volatile uint32_t *)(const void *)(va + 0x108);
	nw_note("nw: rxd %u at [%llu]: msdu_end %#x (tag %u, length %u); +0x8c %#x (tag %u, length %u); +0x108 %#x (tag %u, length %u)%s\n",
	    ++nw_rxd_seen, (unsigned long long)b_now_ms(), w0, (w0 >> 1) & 0x1ff, len0, w1, (w1 >> 1) & 0x1ff, (w1 >> 10) & 0xffff, w2,
	    (w2 >> 1) & 0x1ff, (w2 >> 10) & 0xffff, len0 > 0x88 || ((w1 >> 1) & 0x1ff) != 194 || ((w1 >> 10) & 0xffff) > 0x78 ?
	    " -- NOT THE LAYOUT THE RUNTIME TOLD" : "");
}

static void
b_dma_sync(uint64_t bus, size_t n, int dir)
{
	(void)dir;
	__asm__ volatile ("dsb sy" ::: "memory");
	nw_rxd(bus, n);
}

/*
 * ---- (12377, 2026-11-24) boot-arg nw_bw=1 (nw=1 sets it): the chip's MHI bandwidth-scale requests, looked for --------------
 *
 * Android's cnss2 answers this chip's MHI BW_REQ events (event type 0x50) by changing the PCIe link's speed and width
 * (logs/android-ipc-cnss.txt: "cnss_mhi_bw_scale: Setting link speed:0x1, width:0x1" 50 ms into the calibration run, again
 * at 14.9 s, "speed:0x2" at 19.9 s), and acknowledges each by its sequence number. The runtime's Linux 7.0 MHI core takes
 * the event's speed and width into mhi_link_info and hands MHI_CB_BW_REQ to ath12k, which only logs it -- and Linux 7.0
 * never enables the BW-scale capability, so the chip may never send one. A firmware that waits for an answer it never
 * gets is the lead (it dies at its first all-radio sleep, or ~0.3 s after unicast RX). Here, logged only, nothing answered:
 *
 *   - when the firmware is up (stage 4) and again after each restart, from the runtime's thread (MHI awake: the runtime
 *     holds a device-wake vote): MHIVER, MHICFG, MISCOFF (0x24) and the MHI capability list it starts -- id 3 is
 *     bandwidth scaling; its configuration word (+4) decoded as Qualcomm's downstream MHI writes it ([31:25] the
 *     doorbell, [24] enabled, [23:19] the event ring) -- and the event rings the runtime gave the chip (ECABAP's
 *     context array: base, length, type)
 *   - every 10 ms (the pin thread; host memory only, no register is touched): every element of those rings searched for
 *     type 0x50, each new one said with its speed (dword 1 [31:24]), width (dword 0 [7:0]), sequence (dword 0 [15:8]),
 *     the time, the time since SOL rose, and the link's Gen and width at that moment; the device's read pointer followed
 *     for a count of the events by type
 *   - the runtime's own lines that name BW_REQ ("Received BW_REQ event", "MHI_CB_BW_REQ"), at once
 *   - the PCIe link's changes as they come, the first 64 (nw_link_watch)
 *   - in the 20 s status line: BW_REQs seen, and the events by type since the start
 */
#define NW_BW_RINGS     4
#define NW_BW_SLOTS     256
#define NW_BW_CTXT      44u             /* struct mhi_event_ctxt: intmod, ertype, msivec, rbase, rlen, rp, wp (packed) */

extern bool hakios_pcie_link_ready(void);

static int nw_bw_state = -1;
static int nw_loud_state = -1;

static bool
nw_bw_on(void)
{
	if (nw_bw_state < 0) {
		nw_bw_state = nw_arg_early("nw_bw", 0) != 0;
	}
	return nw_bw_state != 0;
}

/* nw_loud=1: the runtime's every line to the loader's log too (the kernel's alone otherwise) */
static bool
nw_loud(void)
{
	if (nw_loud_state < 0) {
		nw_loud_state = nw_arg_early("nw_loud", 0) != 0;
	}
	return nw_loud_state != 0;
}

/* the rings, as the runtime's thread found them; the pin thread reads them (count 0 while they are being set) */
static struct {
	volatile uint32_t count;
	const uint8_t *ring[NW_BW_RINGS];
	uint32_t slots[NW_BW_RINGS];
	uint64_t rbase[NW_BW_RINGS];
	const uint8_t *ctxt;
} nw_bw;
static uint64_t nw_bw_sig[NW_BW_RINGS][NW_BW_SLOTS];   /* the last type-0x50 element seen in each slot */
static uint32_t nw_bw_seen, nw_bw_types[256], nw_bw_rp_slot[NW_BW_RINGS];
static bool nw_bw_rp_known[NW_BW_RINGS];

/* where our side sees bus address [bus, bus + n) of the radio: a chunk of small buffers or a piece (freed ones are kept) */
static const uint8_t *
nw_bus_to_va(uint64_t bus, uint64_t n)
{
	for (int i = 0; i < CHUNKS; i++) {
		if (chunks[i].base != NULL && bus >= chunks[i].bus && bus + n <= chunks[i].bus + CHUNK_BYTES) {
			return (const uint8_t *)chunks[i].base + (bus - chunks[i].bus);
		}
	}
	for (int i = 0; i < LIVE; i++) {
		if (live[i].p != NULL && bus >= live[i].bus && bus + n <= live[i].bus + live[i].n) {
			return (const uint8_t *)live[i].p + (bus - live[i].bus);
		}
	}
	return NULL;
}

/* a little-endian 64-bit field, 4-byte aligned (the contexts are packed), read as the radio left it */
static uint64_t
nw_rd64(const uint8_t *p)
{
	const volatile uint32_t *w = (const volatile uint32_t *)(const void *)p;

	return (uint64_t)w[1] << 32 | w[0];
}

static uint32_t
nw_mhi_rd(uint32_t offset)
{
	return *(volatile uint32_t *)(nw_pin_bar + offset);
}

/* the capability list and the event rings: on the runtime's thread, with MHI awake */
static void
nw_bw_caps(const char *why)
{
	uint32_t ver, cfg, misc, ner, off, found = 0;
	uint64_t ecabap;
	const uint8_t *ctxt;

	if (nw_pin_bar == NULL || nw_bar_len < 0x100 || !hakios_pcie_link_ready()) {
		nw_note("nw: bw: %s: the link is not up: MHI's registers not read\n", why);
		return;
	}
	ver = nw_mhi_rd(0x08);
	cfg = nw_mhi_rd(0x10);
	misc = nw_mhi_rd(0x24);
	ecabap = (uint64_t)nw_mhi_rd(0x64) << 32 | nw_mhi_rd(0x60);
	ner = (cfg >> 16) & 0xff;
	nw_note("nw: bw: %s at [%llu]: MHIVER %#x, MHICFG %#x (%u event rings, %u of them hardware's; %u channels), MISCOFF %#x, "
	    "event contexts at %#llx\n", why, (unsigned long long)b_now_ms(), ver, cfg, ner, cfg >> 24, cfg & 0xff, misc,
	    (unsigned long long)ecabap);
	/* the capability list: each word [31:24] its id, [23:12] the next one's offset (0: the last) */
	off = misc;
	for (unsigned k = 0; k < 16 && off != 0; k++) {
		uint32_t w;

		if ((off & 3) != 0 || (size_t)off + 8 > nw_bar_len) {
			nw_note("nw: bw: capability offset %#x is not in BAR0 (%#lx bytes): the list ends there\n", off, (unsigned long)nw_bar_len);
			break;
		}
		w = nw_mhi_rd(off);
		if (w == 0xffffffffu) {
			nw_note("nw: bw: capability at %#x reads all ones: the list ends there\n", off);
			break;
		}
		nw_note("nw: bw: capability at %#x: %#x (id %u%s), next at %#x\n", off, w, w >> 24,
		    (w >> 24) == 3 ? ": BANDWIDTH SCALING" : (w >> 24) == 2 ? ": time sync" : "", (w >> 12) & 0xfff);
		if ((w >> 24) == 3) {
			uint32_t c = nw_mhi_rd(off + 4);

			found++;
			nw_note("nw: bw:   its configuration word %#x: %s, event ring %u, doorbell %u (as Qualcomm's downstream MHI "
			    "writes it; Linux 7.0's never does)\n", c, ((c >> 24) & 1) ? "ENABLED" : "not enabled", (c >> 19) & 0x1f, c >> 25);
		}
		off = (w >> 12) & 0xfff;
	}
	nw_note("nw: bw: the chip %s the bandwidth-scaling capability (MHI capability id 3)\n", found ? "ADVERTISES" : "does NOT advertise");

	/* the event rings, by the context array the runtime wrote ECABAP of */
	nw_bw.count = 0;
	__asm__ volatile ("dmb ish" ::: "memory");
	if (ner > NW_BW_RINGS) {
		ner = NW_BW_RINGS;
	}
	ctxt = ecabap != 0 && ner != 0 ? nw_bus_to_va(ecabap, (uint64_t)ner * NW_BW_CTXT) : NULL;
	if (ctxt == NULL) {
		nw_note("nw: bw: the event contexts (%#llx) are not memory the runtime was given here: the rings are not watched\n",
		    (unsigned long long)ecabap);
		return;
	}
	nw_bw.ctxt = ctxt;
	for (uint32_t r = 0; r < ner; r++) {
		const uint8_t *e = ctxt + NW_BW_CTXT * r;
		uint32_t type = *(const volatile uint32_t *)(const void *)(e + 4), msi = *(const volatile uint32_t *)(const void *)(e + 8);
		uint64_t rbase = nw_rd64(e + 12), rlen = nw_rd64(e + 20);
		const uint8_t *ring = rlen >= 16 && rlen <= 16ull * NW_BW_SLOTS && (rlen & 15) == 0 ? nw_bus_to_va(rbase, rlen) : NULL;

		if (ring != nw_bw.ring[r]) {
			bzero(nw_bw_sig[r], sizeof(nw_bw_sig[r]));     /* (another ring: what was seen in its slots is not this one's) */
		}
		nw_bw.ring[r] = ring;
		nw_bw.slots[r] = ring != NULL ? (uint32_t)(rlen / 16) : 0;
		nw_bw.rbase[r] = rbase;
		nw_bw_rp_known[r] = false;
		nw_note("nw: bw: event ring %u: %llu elements at %#llx (type %u, MSI %u)%s\n", r, (unsigned long long)(rlen / 16),
		    (unsigned long long)rbase, type, msi, ring != NULL ? ": watched" : ": NOT memory of ours, not watched");
	}
	__asm__ volatile ("dmb ish" ::: "memory");
	nw_bw.count = ner;
}

/* on the runtime's thread, after each step: the capability and the rings, each time the firmware has come up */
static void
nw_bw_check(void)
{
	static bool was_up;
	static uint32_t times;

	if (!nw_bw_on() || !nw_runtime_present()) {
		return;
	}
	if (nw_wifi_stats.stage < 4) {
		was_up = false;
		return;
	}
	if (was_up) {
		return;
	}
	was_up = true;
	nw_bw_caps(times++ == 0 ? "the firmware is up" : "the firmware is up again");
}

/* on the pin thread, every 10 ms: the rings searched for type 0x50 (host memory only) */
static void
nw_bw_poll(void)
{
	static uint64_t last_ms;
	uint64_t now;
	uint32_t n;

	if (!nw_bw_on()) {
		return;
	}
	now = b_now_ms();
	if (now - last_ms < 10) {
		return;
	}
	last_ms = now;
	n = nw_bw.count;
	__asm__ volatile ("dmb ish" ::: "memory");
	for (uint32_t r = 0; r < n && r < NW_BW_RINGS; r++) {
		const uint8_t *ring = nw_bw.ring[r];
		uint32_t slots = nw_bw.slots[r];

		if (ring == NULL || slots == 0) {
			continue;
		}
		if (!nw_mem_uncached) {
			/* (the elements are the radio's writing only: dropped from our caches -- clean first, so nothing of ours is lost) */
			hakios_cache_flush((uintptr_t)ring, (uintptr_t)ring + 16u * slots);
		}
		/* the device's read pointer (the context's rp, which the chip writes): the events since the last look, by type */
		if (nw_bw.ctxt != NULL) {
			uint64_t rp = nw_rd64(nw_bw.ctxt + NW_BW_CTXT * r + 28);

			if (rp >= nw_bw.rbase[r] && rp < nw_bw.rbase[r] + 16ull * slots) {
				uint32_t at = (uint32_t)((rp - nw_bw.rbase[r]) / 16);

				if (nw_bw_rp_known[r]) {
					for (uint32_t s = nw_bw_rp_slot[r]; s != at; s = (s + 1) % slots) {
						const volatile uint32_t *e = (const volatile uint32_t *)(const void *)(ring + 16u * s);

						nw_bw_types[(e[3] >> 16) & 0xff]++;
					}
				}
				nw_bw_rp_slot[r] = at;
				nw_bw_rp_known[r] = true;
			}
		}
		for (uint32_t s = 0; s < slots; s++) {
			const volatile uint32_t *e = (const volatile uint32_t *)(const void *)(ring + 16u * s);
			uint32_t p0 = e[0], p1 = e[1], d0 = e[2], d1 = e[3], le = 0, ll = 0;
			uint64_t sig;

			if (((d1 >> 16) & 0xff) != 0x50) {
				continue;
			}
			sig = ((uint64_t)d0 << 32 | d1) ^ ((uint64_t)p1 << 32 | p0) ^ 0x5000000000000000ull;
			if (sig == nw_bw_sig[r][s]) {
				continue;
			}
			nw_bw_sig[r][s] = sig;
			nw_bw_seen++;
			(void)hakios_pcie_link_words(&le, &ll);
			nw_note("nw: bw: BW_REQ %u at [%llu] (%llu ms after SOL rose) in event ring %u, slot %u: speed %u, width %u, sequence %u "
			    "(element %08x %08x %08x %08x); the link now Gen %u x%u, nothing answered\n", nw_bw_seen, (unsigned long long)now,
			    nw_sol_rose_at != 0 ? (unsigned long long)(now - nw_sol_rose_at) : 0ull, r, s, d1 >> 24, d0 & 0xff, (d0 >> 8) & 0xff,
			    p0, p1, d0, d1, (ll >> 16) & 0xf, (ll >> 20) & 0x3f);
		}
	}
}

/* in the 20 s status line */
static void
nw_bw_status(void)
{
	char t[240];
	size_t l = 0;

	if (!nw_bw_on()) {
		return;
	}
	t[0] = 0;
	for (unsigned k = 0; k < 256 && l + 24 < sizeof(t); k++) {
		if (nw_bw_types[k] != 0) {
			l += (size_t)snprintf(t + l, sizeof(t) - l, "%s%#x %u", l ? ", " : "", k, nw_bw_types[k]);
		}
	}
	nw_note("nw: bw: %u BW_REQ seen in the rings, %u runtime line(s) of one; events by type since the rings were found: %s\n",
	    nw_bw_seen, nw_bw_runtime_lines, l ? t : "none yet");
}

/*
 * ---- (12377) the radio's files and registers: 16.5's hakios.lx.c (12377's lx.c knows only the WCN6750's) ----------------
 *
 * ath12k's names for the radio's files (ath12k/WCN7860/hw2.0/...) -> the phone's own (fw/ of the image)
 */
extern const uint8_t *hakios_image_file(const char *dir, const char *name, uint64_t *size, int *disk_out);

/*
 * (popsicle 2026-11-27, Wi-Fi agent: the radio's files from the root too) hakios_image_file() first -- the RAM images; the small
 * image (root26-darwin.apfs, fw/ = firmware/popsicle/fw) is md1 in boot A and in boot B (system volume on the storage) alike, so
 * that is where every run found them. A file none of them has is read from the mounted root, /DIR/NAME (the system volume,
 * where the modem's files are) or /hakios/DIR/NAME, whole, once, and kept (the runtime keeps firmware pointers, as image.c's).
 * With root_apfs= the root is the loader's 4 MB boot image (no /fw) until init has moved to the system volume: waited for,
 * 60 s at most, once a boot. Board/pcie.c's SBL read (amss20.bin) goes through here too.
 */
const uint8_t *hakios_nw_fw_file(const char *dir, const char *name, uint64_t *size, int *disk_out);

#define NW_ROOT_KEPT    24
static struct {
	char path[96];
	uint8_t *data;
	uint64_t size;
} nw_root_kept[NW_ROOT_KEPT];
static LCK_GRP_DECLARE(nw_root_grp, "hakios_nw_root");
static LCK_MTX_DECLARE(nw_root_lock, &nw_root_grp);

static bool
nw_root_has(const char *path)
{
	vnode_t vnode = NULLVP;

	if (rootvnode == NULLVP || vnode_lookup(path, 0, &vnode, vfs_context_kernel()) != 0) {
		return false;
	}
	vnode_put(vnode);
	return true;
}

static uint8_t *
nw_root_read(const char *path, uint64_t *size)
{
	vfs_context_t context = vfs_context_kernel();
	vnode_t vnode = NULLVP;
	struct vnode_attr attributes;
	uint8_t *data;
	int left = 0, error;

	if (rootvnode == NULLVP || vnode_lookup(path, 0, &vnode, context) != 0) {
		return NULL;
	}
	VATTR_INIT(&attributes);
	VATTR_WANTED(&attributes, va_data_size);
	if (vnode_getattr(vnode, &attributes, context) != 0 || attributes.va_data_size == 0 ||
	    attributes.va_data_size > (64ull << 20)) {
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
		nw_note("nw: fw: %s: read error %d, %d bytes left\n", path, error, left);
		kfree_data(data, attributes.va_data_size);
		return NULL;
	}
	*size = attributes.va_data_size;
	return data;
}

const uint8_t *
hakios_nw_fw_file(const char *dir, const char *name, uint64_t *size, int *disk_out)
{
	static bool waited;
	const uint8_t *file = hakios_image_file(dir, name, size, disk_out);
	char paths[2][96];

	if (file != NULL) {
		return file;
	}
	snprintf(paths[0], sizeof(paths[0]), "/%s/%s", dir, name);
	snprintf(paths[1], sizeof(paths[1]), "/hakios/%s/%s", dir, name);
	lck_mtx_lock(&nw_root_lock);
	for (unsigned i = 0; i < NW_ROOT_KEPT; i++) {
		if (nw_root_kept[i].data != NULL && strcmp(nw_root_kept[i].path, paths[0]) == 0) {
			*size = nw_root_kept[i].size;
			lck_mtx_unlock(&nw_root_lock);
			return nw_root_kept[i].data;
		}
	}
	lck_mtx_unlock(&nw_root_lock);
	/* the system volume not yet the root (no /fw at all): wait for it, once a boot */
	if (!waited) {
		unsigned t;

		for (t = 0; t < 300 && !nw_root_has("/fw"); t++) {
			delay_for_interval(200, NSEC_PER_MSEC);
		}
		waited = true;
		if (t != 0) {
			nw_note("nw: fw: waited %u ms for the root's /fw (%s)\n", t * 200, t < 300 ? "there" : "NOT there");
		}
	}
	for (unsigned p = 0; p < 2; p++) {
		uint64_t length = 0;
		uint8_t *data = nw_root_read(paths[p], &length);

		if (data == NULL) {
			continue;
		}
		lck_mtx_lock(&nw_root_lock);
		for (unsigned i = 0; i < NW_ROOT_KEPT; i++) {
			if (nw_root_kept[i].data == NULL) {
				strlcpy(nw_root_kept[i].path, paths[0], sizeof(nw_root_kept[i].path));
				nw_root_kept[i].size = length;
				nw_root_kept[i].data = data;
				break;
			}
		}
		lck_mtx_unlock(&nw_root_lock);
		nw_note("nw: fw: %s: in no RAM image, read from the root's %s (%llu bytes)\n", name, paths[p], length);
		*size = length;
		if (disk_out != NULL) {
			*disk_out = -1;
		}
		return data;
	}
	nw_note("nw: fw: %s/%s: in no RAM image and not on the root\n", dir, name);
	return NULL;
}

static const struct {
	const char *linux_name, *phone_name;
} peach_files[] = {
	{ "amss.bin", "amss20.bin" },
	{ "m3.bin", "phy_ucode20.elf" },
	{ "aux_ucode.bin", "aux_ucode20.elf" },
	/* Xiaomi's cnss2 sends its own regulatory database, not Qualcomm's (cnss2.ko, cnss_wlfw_bdf_dnld_send_sync) */
	{ "regdb.bin", "regdb_xiaomi.bin" },
	/* the TME-L patch, which ath12k has no name for: Android's cnss2 sends it before the board data */
	{ "tmel.bin", "tmel_peach_20.elf" },
	/* the QDSS trace configuration the firmware waits for after M3 and AUX (Android sends qdss_trace_config_v2.cfg) */
	{ "qdss_trace_config.cfg", "qdss_trace_config_v2.cfg" },
	/* the radio's address (Android's persist/wlan/wlan_mac.bin): read by the runtime and sent over QMI */
	{ "wlan_mac.bin", "wlan_mac.bin" },
};

static const uint8_t *
peach_file(const char *name, uint64_t *size)
{
	const char *base = strrchr(name, '/') ? strrchr(name, '/') + 1 : name;
	char board_name[16];
	uint32_t id = 0, old = 0;

	for (unsigned i = 0; i < sizeof(peach_files) / sizeof(peach_files[0]); i++) {
		if (strcmp(base, peach_files[i].linux_name) == 0) {
			say("firmware %s is fw/%s\n", name, peach_files[i].phone_name);
			return hakios_nw_fw_file("fw", peach_files[i].phone_name, size, NULL);
		}
	}
	if (strcmp(base, "board.bin") == 0) {
		/* peach_board=N: fw/bdwlan.eNN (N in hex), as Android picks by the board id */
		if (PE_parse_boot_argn("peach_board", &id, sizeof(id))) {
			snprintf(board_name, sizeof(board_name), "bdwlan.e%02x", id & 0xff);
			say("firmware %s is fw/%s\n", name, board_name);
			return hakios_nw_fw_file("fw", board_name, size, NULL);
		}
		/* Android's own IPC log of this phone: "peach/bd_p2.elf, size: 125288"; peach_bdwlan=1: fw/bdwlan.elf */
		if (PE_parse_boot_argn("peach_bdwlan", &old, sizeof(old)) && old != 0) {
			say("firmware %s is fw/bdwlan.elf\n", name);
			return hakios_nw_fw_file("fw", "bdwlan.elf", size, NULL);
		}
		say("firmware %s is fw/bd_p2.elf (Android's choice for this phone)\n", name);
		return hakios_nw_fw_file("fw", "bd_p2.elf", size, NULL);
	}
	say("firmware %s: not one the phone has (peach_board=N gives board.bin)\n", name);
	return NULL;
}

static int
nw_firmware(const char *name, const void **data, unsigned long *size)
{
	uint64_t length = 0;
	const uint8_t *file = peach_file(name, &length);

	if (file == NULL) {
		return ENOENT;
	}
	*data = file;
	*size = (unsigned long)length;
	return 0;
}

/* the radio's registers (BAR0, and what its firmware names), mapped as a device's */
static void *
nw_map_registers(unsigned long long physical, unsigned long size)
{
	unsigned long long page = trunc_page(physical);
	vm_offset_t mapped = ml_io_map_unmappable((vm_offset_t)page, (vm_size_t)(round_page(physical + size) - page), VM_WIMG_IO);

	return mapped == 0 ? NULL : (void *)(mapped + (physical - page));
}

static int
b_fw_get(const char *name, const uint8_t **data, size_t *size)
{
	const void *d = NULL;
	unsigned long s = 0;
	int r = nw_firmware(name, &d, &s);

	if (r != 0) {
		return -1;
	}
	*data = d;
	*size = s;
	return 0;
}

static uint32_t pcie_cap;
static uint16_t nw_msi_cap;
static uint32_t nw_msi_shadow[4];
static bool nw_msi_have[4];

static int
b_cfg_read(int off, int size, uint32_t *v)
{
	uint32_t o = (uint32_t)off;

	if (o & 0x80000000u) {
		if (pcie_cap == 0) {
			return -1;
		}
		o = pcie_cap + (o & 0x7fffffffu);
	}
	*v = hakios_pcie_config_read(o, (uint32_t)size);
	return 0;
}

static int
b_cfg_write(int off, int size, uint32_t v)
{
	uint32_t o = (uint32_t)off;

	if (o & 0x80000000u) {
		if (pcie_cap == 0) {
			return -1;
		}
		o = pcie_cap + (o & 0x7fffffffu);
	}
	/* what the runtime writes to the chip's MSI capability is kept, to be written again after a power cycle */
	if (nw_msi_cap != 0 && o >= nw_msi_cap && o < (uint32_t)nw_msi_cap + 16u) {
		uint32_t idx = (o - nw_msi_cap) / 4, shift = 8 * (o & 3), mask = size == 4 ? 0xffffffffu : (size == 2 ? 0xffffu : 0xffu) << shift;

		if (!nw_msi_have[idx]) {
			nw_msi_shadow[idx] = hakios_pcie_config_read(o & ~3u, 4);
			nw_msi_have[idx] = true;
		}
		nw_msi_shadow[idx] = (nw_msi_shadow[idx] & ~mask) | (size == 4 ? v : ((v << shift) & mask));
	}
	hakios_pcie_config_write(o, (uint32_t)size, v);
	return 0;
}

/* ... and written again, the address and the data before the control word that enables it */
static void
nw_msi_replay(void)
{
	if (nw_msi_cap == 0) {
		return;
	}
	for (int i = 3; i >= 0; i--) {
		if (nw_msi_have[i]) {
			hakios_pcie_config_write((uint32_t)nw_msi_cap + 4u * (uint32_t)i, 4, nw_msi_shadow[i]);
		}
	}
	say("MSI written again: control %#x, address %#x:%#x, data %#x\n", nw_msi_shadow[0], nw_msi_shadow[2], nw_msi_shadow[1], nw_msi_shadow[3]);
}

/* a page of ours that the radio can write to: every vector's message lands in it (the runtime polls the chip, not this) */
static int
b_msi_target(uint32_t *lo, uint32_t *hi, uint32_t *data)
{
	static vm_offset_t va;
	static uint64_t iova;

	if (va == 0) {
		if (kmem_alloc(kernel_map, &va, PAGE_SIZE, KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
			va = 0;
			return -1;
		}
		hakios_dcache_to_memory((const void *)va, PAGE_SIZE);
		nw_uncache(va, PAGE_SIZE);
		iova = hakios_pcie_dma_map(va, PAGE_SIZE);
	}
	if (iova == 0) {
		return -1;
	}
	*lo = (uint32_t)(iova + 0x40);
	*hi = (uint32_t)((iova + 0x40) >> 32);
	*data = 0;
	return 0;
}

static void *
b_map_phys(uint64_t pa, size_t n)
{
	return nw_map_registers(pa, n);
}

/* ---- the firmware's reason: its dump, made by host SOL (cnss2's cnss_pci_assert_host_sol), read where it landed ---------- */

static bool
has(const char *hay, const char *needle)
{
	size_t n = strlen(needle);

	for (; *hay; hay++) {
		if (strncmp(hay, needle, n) == 0) {
			return true;
		}
	}
	return false;
}

static void
dump_scan(void)
{
	/*
	 * Every readable text of the dump that looks like a message the firmware wrote while it ran, not a format string of its
	 * code (no '%'): 24 or more characters, at least two spaces, mostly letters, digits and punctuation, not one letter
	 * repeated. In the order they lie in the memory of each piece; a text the same as the one before is said once.
	 */
	unsigned shown = 0;
	static char prev[100];

	for (int i = 0; i < LIVE && shown < 150; i++) {
		const char *mem = live[i].p;
		size_t run = 0, start = 0;

		if (mem == NULL || live[i].free) {
			continue;
		}
		for (size_t at = 0; at <= live[i].n && shown < 150; at++) {
			char c = at < live[i].n ? mem[at] : 0;

			if (c >= 0x20 && c < 0x7f) {
				if (run++ == 0) {
					start = at;
				}
				continue;
			}
			if (run >= 24) {
				char line[100];
				size_t n = run < sizeof(line) - 1 ? run : sizeof(line) - 1, spaces = 0, letters = 0, same = 0;
				bool percent = false;

				memcpy(line, mem + start, n);
				line[n] = 0;
				for (size_t k = 0; k < n; k++) {
					spaces += line[k] == ' ';
					letters += (line[k] >= 'a' && line[k] <= 'z') || (line[k] >= 'A' && line[k] <= 'Z') || (line[k] >= '0' && line[k] <= '9');
					percent |= line[k] == '%';
					same += k > 0 && line[k] == line[k - 1];
				}
				if (!percent && spaces >= 2 && letters * 10 >= n * 6 && same * 2 < n && strcmp(line, prev) != 0) {
					nw_note("nw: log: piece %d (%lu KB) +%#lx: %s\n", i, (unsigned long)(live[i].n >> 10), (unsigned long)start, line);
					strlcpy(prev, line, sizeof(prev));
					shown++;
				}
			}
			run = 0;
		}
	}
	nw_note("nw: log: %u texts\n", shown);
}

/*
 * 2026-11-12, boot-arg nw_ramsnap=1: the dead firmware's memory for the computer. The firmware runs out of the host's
 * pieces, so at a stop all of it is here; every piece of 64 KB or more is copied, the largest first (a restart hands the
 * pieces out again, zeroed), behind a header, and /dev/hakios-nwram reads the copy (userland: jb-persist.sh nwram_watch).
 */
#define NW_RAM_MOST 96
struct nw_ram_head {
	char magic[8];                  /* "NWRAM001" */
	uint32_t head_bytes, pieces, why, serial;       /* why: 1 SOL fell, 2 silent */
	uint64_t ms, sol_rose_ms, total;
	struct { uint32_t index, flags; uint64_t bus, bytes, offset; } piece[NW_RAM_MOST];      /* flags: 1 = freed by the driver */
};
static struct nw_ram_head *nw_ram;
static size_t nw_ram_room, nw_ram_bytes;
static volatile uint32_t nw_ram_state;  /* 0 none, 1 being made, 2 ready, 3 read to its end */
static uint32_t nw_ram_serial;
static int nw_ram_major = -1;
static bool nw_ram_fresh;

static int
nw_ram_dev_open(__unused dev_t dev, __unused int flags, __unused int type, __unused struct proc *p)
{
	nw_ram_fresh = nw_ram_state == 2;       /* one already read to its end is not given again */
	return 0;
}

static int
nw_ram_dev_close(__unused dev_t dev, __unused int flags, __unused int type, __unused struct proc *p)
{
	return 0;
}

static int
nw_ram_dev_read(__unused dev_t dev, struct uio *uio, __unused int ioflag)
{
	off_t at = uio_offset(uio);
	size_t n;

	if (nw_ram == NULL || nw_ram_state < 2 || !nw_ram_fresh) {
		return 0;
	}
	if (at < 0 || (size_t)at >= nw_ram_bytes) {
		if (nw_ram_state == 2) {
			nw_ram_state = 3;
		}
		return 0;
	}
	n = nw_ram_bytes - (size_t)at;
	if (n > (size_t)uio_resid(uio)) {
		n = (size_t)uio_resid(uio);
	}
	if (n > 0x100000) {
		n = 0x100000;
	}
	return uiomove((caddr_t)nw_ram + at, (int)n, uio);
}

static const struct cdevsw nw_ram_cdevsw = {
	.d_open = nw_ram_dev_open, .d_close = nw_ram_dev_close, .d_read = nw_ram_dev_read, .d_write = eno_rdwrt,
	.d_ioctl = eno_ioctl, .d_stop = eno_stop, .d_reset = eno_reset, .d_select = eno_select,
	.d_mmap = eno_mmap, .d_strategy = eno_strat, .d_type = 0
};

static void
nw_ram_snap(const char *why)
{
	static int order[NW_RAM_MOST];
	uint32_t count = 0;
	size_t total = 0, need;
	uint64_t t0 = b_now_ms();
	vm_offset_t va = 0;

	if (nw_arg_early("nw_ramsnap", 0) == 0) {
		return;
	}
	if (nw_ram_state == 1 || nw_ram_state == 2) {
		nw_note("nw: ram: the snapshot before (%u) was not read yet: none taken at [%llu] (%s)\n", nw_ram_serial,
		    (unsigned long long)t0, why);
		return;
	}
	nw_ram_state = 1;
	/* the pieces, the largest first */
	for (;;) {
		int best = -1;

		for (int i = 0; i < LIVE; i++) {
			bool taken = false;

			if (live[i].p == NULL || live[i].n < 65536) {
				continue;
			}
			for (uint32_t k = 0; k < count; k++) {
				taken |= order[k] == i;
			}
			if (!taken && (best < 0 || live[i].n > live[best].n)) {
				best = i;
			}
		}
		if (best < 0 || count >= NW_RAM_MOST || total + live[best].n > (160u << 20)) {
			break;
		}
		order[count++] = best;
		total += live[best].n;
	}
	need = round_page(sizeof(struct nw_ram_head) + total);
	if (nw_ram == NULL || nw_ram_room < need) {
		if (nw_ram != NULL) {
			kmem_free(kernel_map, (vm_offset_t)nw_ram, nw_ram_room);
			nw_ram = NULL;
			nw_ram_room = 0;
		}
		if (kmem_alloc(kernel_map, &va, need, KMA_KOBJECT | KMA_DATA, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
			nw_note("nw: ram: no %lu KB for the snapshot\n", (unsigned long)(need >> 10));
			nw_ram_state = 0;
			return;
		}
		nw_ram = (struct nw_ram_head *)va;
		nw_ram_room = need;
	}
	bzero(nw_ram, sizeof(*nw_ram));
	memcpy(nw_ram->magic, "NWRAM001", 8);
	nw_ram->head_bytes = sizeof(*nw_ram);
	nw_ram->pieces = count;
	nw_ram->why = why[0] == 'S' ? 1 : 2;
	nw_ram->serial = ++nw_ram_serial;
	nw_ram->ms = t0;
	nw_ram->sol_rose_ms = nw_sol_rose_at;
	nw_ram->total = total;
	{
		size_t at = sizeof(*nw_ram);

		for (uint32_t k = 0; k < count; k++) {
			int i = order[k];

			nw_ram->piece[k].index = (uint32_t)i;
			nw_ram->piece[k].flags = live[i].free ? 1 : 0;
			nw_ram->piece[k].bus = live[i].bus;
			nw_ram->piece[k].bytes = live[i].n;
			nw_ram->piece[k].offset = at;
			memcpy((char *)nw_ram + at, live[i].p, live[i].n);
			at += live[i].n;
		}
		nw_ram_bytes = at;
	}
	if (nw_ram_major < 0) {
		nw_ram_major = cdevsw_add(-1, &nw_ram_cdevsw);
		if (nw_ram_major < 0 ||
		    devfs_make_node(makedev(nw_ram_major, 0), DEVFS_CHAR, UID_ROOT, GID_WHEEL, 0600, "hakios-nwram") == NULL) {
			nw_note("nw: ram: /dev/hakios-nwram cannot be made\n");
		}
	}
	nw_ram_state = 2;
	nw_note("nw: ram: snapshot %u (%s) at [%llu]: %u pieces, %lu KB, copied in %llu ms; /dev/hakios-nwram has it\n", nw_ram_serial,
	    why, (unsigned long long)t0, count, (unsigned long)(nw_ram_bytes >> 10), (unsigned long long)(b_now_ms() - t0));
}

/*
 * 2026-11-12, boot-arg nw_diag_ram=N (KB): the last 32 bytes of the last diag event the firmware sent, looked for in every
 * piece the radio has; at each place found (up to 4): 2 KB before and N KB after as "nw: dr <piece> <offset> <hex>".
 */
static void
nw_diag_ram_dump(void)
{
	static const char hex[] = "0123456789abcdef";
	uint32_t kb = nw_arg_early("nw_diag_ram", 0), h = nw_diag_head, found = 0;
	uint8_t pat[32];

	if (kb == 0) {
		return;
	}
	if (kb > 64) {
		kb = 64;
	}
	if (h < 64) {
		nw_note("nw: diag ram: no diag event was sent yet at [%llu]\n", (unsigned long long)b_now_ms());
		goto by_header;
	}
	for (uint32_t i = 0; i < sizeof(pat); i++) {
		pat[i] = nw_diag_ring[(h - sizeof(pat) + i) % NW_DIAG_RING];
	}
	nw_note("nw: diag ram: looking for %02x%02x%02x%02x %02x%02x%02x%02x ... %02x%02x%02x%02x (the last sent event's end) at [%llu]\n",
	    pat[0], pat[1], pat[2], pat[3], pat[4], pat[5], pat[6], pat[7], pat[28], pat[29], pat[30], pat[31],
	    (unsigned long long)b_now_ms());
	for (int i = 0; i < LIVE && found < 4; i++) {
		const uint8_t *mem = (const uint8_t *)live[i].p;
		size_t n = live[i].n;

		if (mem == NULL || live[i].free || n < 65536) {
			continue;
		}
		for (size_t at = 0; at + sizeof(pat) <= n && found < 4; at++) {
			size_t from, to;

			if (mem[at] != pat[0] || memcmp(mem + at, pat, sizeof(pat)) != 0) {
				continue;
			}
			found++;
			from = at > 2048 ? (at - 2048) & ~(size_t)63 : 0;
			to = at + sizeof(pat) + (size_t)kb * 1024;
			if (to > n) {
				to = n;
			}
			nw_note("nw: diag ram: found (%u) in piece %d (%lu KB, radio address %#llx) at +%#lx; dump from +%#lx to +%#lx\n", found, i,
			    (unsigned long)(n >> 10), (unsigned long long)live[i].bus, (unsigned long)at, (unsigned long)from, (unsigned long)to);
			for (size_t off = from; off < to; off += 64) {
				char line[132];
				size_t k = to - off < 64 ? to - off : 64;

				for (size_t j = 0; j < k; j++) {
					line[2 * j] = hex[mem[off + j] >> 4];
					line[2 * j + 1] = hex[mem[off + j] & 15];
				}
				line[2 * k] = 0;
				nw_note("nw: dr %d %08lx %s\n", i, (unsigned long)off, line);
			}
			at += sizeof(pat);
		}
	}
	nw_note("nw: diag ram: %u place(s) found\n", found);
by_header:
	if (found == 0) {	/* (2026-11-12) by the log buffers' own header: the newest one and what lies before it */
		int best_i = -1;
		size_t best_at = 0;
		uint32_t best_t = 0, heads = 0;

		for (int i = 0; i < LIVE; i++) {
			const uint8_t *mem = (const uint8_t *)live[i].p;
			size_t n = live[i].n;

			if (mem == NULL || live[i].free || n < 0x100000) {
				continue;
			}
			for (size_t at = 0; at + 28 <= n; at += 4) {
				const uint32_t *wd = (const uint32_t *)(const void *)(mem + at);

				if (wd[3] != 0x00010008u || wd[0] != 0x00020004u || wd[2] != 0 || wd[5] != 0 || wd[6] != 0x07000000u) {
					continue;
				}
				heads++;
				if (best_i < 0 || (int32_t)(wd[4] - best_t) > 0) {
					best_i = i;
					best_at = at;
					best_t = wd[4];
				}
			}
		}
		if (best_i < 0) {
			nw_note("nw: diag ram: no log buffer header found\n");
		} else {
			const uint8_t *mem = (const uint8_t *)live[best_i].p;
			size_t to = best_at + 0x600, from;

			if (to > live[best_i].n) {
				to = live[best_i].n;
			}
			from = to > (size_t)kb * 1024 ? (to - (size_t)kb * 1024) & ~(size_t)63 : 0;
			nw_note("nw: diag ram: %u log buffer header(s); newest buffer at +%#lx (time base %#x) in piece %d; dump from +%#lx to +%#lx\n",
			    heads, (unsigned long)best_at, best_t, best_i, (unsigned long)from, (unsigned long)to);
			for (size_t off = from; off < to; off += 64) {
				char line[132];
				size_t k = to - off < 64 ? to - off : 64;

				for (size_t j = 0; j < k; j++) {
					line[2 * j] = hex[mem[off + j] >> 4];
					line[2 * j + 1] = hex[mem[off + j] & 15];
				}
				line[2 * k] = 0;
				nw_note("nw: dr %d %08lx %s\n", best_i, (unsigned long)off, line);
			}
		}
	}
}

/* (2026-11-10: its lines into the loader's log, nw_note, as iOS keeps the kernel's own messages) */
static void
sol_crash(void)
{
	nw_note("nw: SOL: dev SOL (gpio%d) reads %d; host SOL (gpio%d) driven high\n", PIN_DEV_SOL, hakios_pcie_gpio_get(PIN_DEV_SOL),
	    PIN_HOST_SOL);
	hakios_pcie_gpio_set(PIN_HOST_SOL, true);
	for (int i = 0; i < 30; i++) {
		delay_for_interval(100, NSEC_PER_MSEC);
		if (hakios_pcie_gpio_get(PIN_DEV_SOL)) {
			nw_note("nw: SOL: dev SOL went high after %d ms: the firmware answers\n", (i + 1) * 100);
			break;
		}
	}
	nw_note("nw: SOL: dev SOL %d; waiting 6 s for the dump\n", hakios_pcie_gpio_get(PIN_DEV_SOL));
	delay_for_interval(6000, NSEC_PER_MSEC);
	dump_scan();
}

/*
 * tools/mk-ath12k.sh 11n: the runtime's RAM dump request found a firmware too stuck to answer it (-5, 2026-11-10 09:55: MHI M0,
 * mission mode, all WMI commands taken by the copy engine, no credits back = the firmware's processor hung, not crashed). Host SOL
 * is the chip's own crash line (cnss2 raises it "to retry RDDM"): raised, the dump waited for and searched, then lowered again.
 */
void hakios_dada_wifi_sol_now(void);
void
hakios_dada_wifi_sol_now(void)
{
	uint32_t want = 1;

	PE_parse_boot_argn("nw_rddm", &want, sizeof(want));
	if (want < 1) {
		return;
	}
	sol_crash();
	hakios_pcie_gpio_set(PIN_HOST_SOL, false);
}

/* ---- the hooks of the object's patches: its own board's defaults ------------------------------------- */

/* (12377) Bluetooth's half brought back after a cold cycle (16.5's hakios.bt.c; nw_btcycle=1 only): a driver that has it
 * replaces this stand-in */
bool hakios_bt_recycle(void);
__attribute__((weak)) bool
hakios_bt_recycle(void)
{
	return false;
}

int hakios_dada_wifi_skip_nss(void);
int hakios_dada_wifi_idle_ps(void);
int hakios_dada_wifi_hw_mode(void);
int hakios_dada_wifi_sar(void);
int hakios_dada_wifi_passive(void);
int hakios_dada_wifi_nm_modem(void);
uint32_t hakios_dada_wifi_credits(uint32_t offered);
uint32_t hakios_dada_wifi_vcmode(void);
int hakios_dada_wifi_coex(void);
int hakios_dada_wifi_sol_crash(void);
int hakios_dada_wifi_cbc_cold(void);
int hakios_dada_wifi_rddm_seen(uint64_t since);
int hakios_dada_wifi_no_cbc(void);
void hakios_dada_wifi_settle(void);
int hakios_dada_wifi_just_cycled(void);
void hakios_dada_wifi_cycle(void);
void hakios_dada_wifi_note(const char *what);
uint64_t hakios_dada_wifi_features(uint64_t own);

/* the tuning hooks of the other port's patches, by boot-args nw_* (dada's dadawifi_*): each run can try another combination */
static uint32_t
nw_arg(const char *name, uint32_t def)
{
	uint32_t v = nw_base_def(name, def);

	(void)PE_parse_boot_argn(name, &v, sizeof(v));
	return v;
}

int hakios_dada_wifi_skip_nss(void) { return (int)nw_arg("nw_nonss", 0); }
int hakios_dada_wifi_idle_ps(void) { return nw_arg("nw_noidleps", 0) == 0; }
int hakios_dada_wifi_hw_mode(void) { uint32_t m = nw_arg("nw_hwmode", 1); return m == 255 ? -1 : (int)m; }
int hakios_dada_wifi_sar(void) { return (int)nw_arg("nw_sar", 0); }
/* (wifi-2, tools/mk-ath12k.sh 12g) nw_hostcap=N: what Android's host capability message has and ath12k's has not -- 1 the DDR
 * range 0x18000000 + 0x98010000, 2 the wake MSI 13, 4 the platform's name. nw_bw=2: MHI bandwidth scaling enabled (event ring
 * 0) and each request acknowledged as done, nothing changed; 3: refused (0xf); 4 (2026-11-27): the link changed as asked
 * (board/pcie.c hakios_pcie_set_link), then acknowledged -- as Android (nw_bw_service) */
int hakios_dada_wifi_hostcap(void);
int hakios_dada_wifi_hostcap(void) { return (int)nw_arg("nw_hostcap", 0); }
int hakios_dada_wifi_bw(void);
int hakios_dada_wifi_bw(void) { return (int)nw_arg("nw_bw", 0); }
/* (2026-11-28, WI-FI REDO, mk-ath12k.sh 13b) the runtime's bits of nw_a: 8 the 13 vdev params cld3 sends with a new vdev
 * (WMI_SET_MULTIPLE_PDEV_VDEV_PARAM in its capture), 16 no RX_DECAP_TYPE when it would be native Wi-Fi (cld3 never sends
 * it), 32 the pdev params cld3 sends (HYST_EN 1, 0x97 0, 0x88 0, 0x98 1, 0x9d 5, 0xa0 0x17, 0xc3 0, 0xc4 0, 0xdb 0) */
int hakios_dada_wifi_astart(void);
int hakios_dada_wifi_astart(void) { return (int)nw_arg("nw_a", 0); }
int hakios_dada_wifi_passive(void) { return (int)nw_arg("nw_passive", 0); }
/* tools/mk-ath12k.sh 20b: the scan vdev kept from one scan to the next (2026-11-07) */
int hakios_dada_wifi_keep_scan_vdev(void);
int hakios_dada_wifi_keep_scan_vdev(void) { return (int)nw_arg("nw_keepvdev", 0); }     /* (no effect on the hangs: off) */
/*
 * nw_nmmodem: 0 = ath12k's own choice, 1 = always, 2 = never send the host capability's nm_modem bits ("not a Qualcomm platform",
 * internal sleep clock, PCIe global reset). Default 2 since 2026-11-07: this IS a Qualcomm platform (Android sends none of them);
 * with them a firmware try reached a scan ~6% of the time (2 of 36), without them ~38% (5 of 13; 5 boots of 5 scanned).
 */
int hakios_dada_wifi_nm_modem(void) { return (int)nw_arg("nw_nmmodem", 2); }
uint32_t hakios_dada_wifi_credits(uint32_t offered) { uint32_t m = nw_arg("nw_credits", 0); return m != 0 && m < offered ? m : offered; }
uint32_t hakios_dada_wifi_vcmode(void) { return nw_arg("nw_vcmode", 0); }
int hakios_dada_wifi_coex(void) { return (int)nw_arg("nw_coex", 0); }
/* tools/mk-ath12k.sh 11d (2026-11-09): the firmware's HTT extended statistics asked for only with boot-arg nw_httstats=1 */
int hakios_dada_wifi_htt_stats(void);
int hakios_dada_wifi_htt_stats(void) { return (int)nw_arg("nw_httstats", 0); }
/* tools/mk-ath12k.sh 11e (2026-11-09): data as native-Wi-Fi frames made by the runtime, no Ethernet offload (nw_nwifi=0: offload) */
int hakios_dada_wifi_nwifi(void);
int hakios_dada_wifi_radios(void); int hakios_dada_wifi_radios(void) { return (int)nw_arg("nw_radios", 1); }   /* 12-05: mk-ath12k.sh 31 */
int hakios_dada_wifi_band(void); int hakios_dada_wifi_band(void) { return (int)nw_arg("nw_band", 0); }   /* 12-04: 2 = 2.4 GHz only, 5 = 5 GHz only */
int hakios_dada_wifi_nwifi(void) { return (int)nw_arg("nw_nwifi", 0); }     /* default 0 since 20:40: native wifi died the same way */
/* tools/mk-ath12k.sh 11i / 11j (2026-11-10): Block Ack answered (boot-arg nw_ba=0: declined) and the reorder queue set up with
 * Android's command 0x6026 (nw_reoqv2=0: ath12k's 0x6013) -- from the WMI comparison with Android's capture */
/* tools/mk-ath12k.sh 11m (2026-11-10): one MHI device-wake vote held for good (boot-arg nw_keepawake=0: not) */
int hakios_dada_wifi_keep_awake(void);
int hakios_dada_wifi_keep_awake(void) { return (int)nw_arg("nw_keepawake", 1); }
/* tools/mk-ath12k.sh 11o (2026-11-10): the first scan after a start or restart held this many ms (boot-arg nw_scan_wait_ms) */
int hakios_dada_wifi_scan_wait(void);
int hakios_dada_wifi_scan_wait(void) { return (int)nw_arg("nw_scan_wait_ms", 0); }
/* tools/mk-ath12k.sh 11p (2026-11-10): the PCSS recovery status sent as Android's cnss2 does (boot-arg nw_pcss, 0 = not sent) */
int hakios_dada_wifi_pcss(void);
int hakios_dada_wifi_pcss(void) { return (int)nw_arg("nw_pcss", 1); }
/* tools/mk-ath12k.sh 11q / 11r (2026-11-10) */
int hakios_dada_wifi_pinres(void);
int hakios_dada_wifi_pinres(void) { return (int)nw_arg("nw_pinres", 0); }
int hakios_dada_wifi_recbc(void);
int hakios_dada_wifi_recbc(void) { return (int)nw_arg("nw_recbc", 0); }
/* tools/mk-ath12k.sh 11t: nw_imps=0 = idle power save told off before the HTT ring setup */
int hakios_dada_wifi_imps_early(void);
int hakios_dada_wifi_imps_early(void) { return (int)nw_arg("nw_imps", 1); }
/* tools/mk-ath12k.sh 11v (2026-11-11): nw_ps=1 = station power save on after the keys, as Android */
int hakios_dada_wifi_ps(void);
int hakios_dada_wifi_ps(void) { return (int)nw_arg("nw_ps", 0); }
/* tools/mk-ath12k.sh 11w (2026-11-11): nw_txpwr = TX power cap in dBm (0 = none), nw_dpd=0 = PA pre-distortion off */
int hakios_dada_wifi_txpwr(void);
int hakios_dada_wifi_txpwr(void) { return (int)nw_arg("nw_txpwr", 0); }
int hakios_dada_wifi_dpd(void);
int hakios_dada_wifi_dpd(void) { return (int)nw_arg("nw_dpd", 1); }
int hakios_dada_wifi_ilp(void);
int hakios_dada_wifi_ilp(void) { return (int)nw_arg("nw_ilp", 0); }	/* mk-ath12k.sh 34 */
uint32_t hakios_dada_wifi_flag1(int which);
uint32_t hakios_dada_wifi_flag1(int which) { return which ? nw_arg("nw_flags2", 0) : nw_arg("nw_flag1", 0); }	/* mk-ath12k.sh 35 */
uint32_t hakios_dada_wifi_ast(int which);
uint32_t hakios_dada_wifi_ast(int which) { return which ? nw_arg("nw_asthash", 0) : nw_arg("nw_astidx", 0); }	/* mk-ath12k.sh 37 */
uint32_t hakios_dada_wifi_tcl(int which);
uint32_t hakios_dada_wifi_tcl(int which) { return which ? nw_arg("nw_tclbank", 0) : nw_arg("nw_tclmeta", 0); }	/* mk-ath12k.sh 38 */
int hakios_dada_wifi_dbglog(void);
int hakios_dada_wifi_dbglog(void) { return (int)nw_arg("nw_dbglog", 0); }	/* mk-ath12k.sh 40 */
void hakios_dada_wifi_pmap(uint32_t what, uint32_t a, uint32_t b, uint32_t c, uint32_t d, uint32_t e, uint32_t f);
void hakios_dada_wifi_pmap(uint32_t what, uint32_t a, uint32_t b, uint32_t c, uint32_t d, uint32_t e, uint32_t f)	/* 37b */
{
	nw_note("nw: peer map %s: %#x %#x %#x %#x %#x %#x\n", what == 0 ? "raw" : "set", a, b, c, d, e, f);
}
/* tools/mk-ath12k.sh 11x (2026-11-11): nw_m2_hold = ms the first handshake message 1 stays unanswered */
int hakios_dada_wifi_m2_hold(void);
int hakios_dada_wifi_m2_hold(void) { return (int)nw_arg("nw_m2_hold", 0); }
/* tools/mk-ath12k.sh 11y (2026-11-11): nw_eapol_eth=1 = the handshake frames as Ethernet frames (as cld3) */
int hakios_dada_wifi_eapol_eth(void);
int hakios_dada_wifi_eapol_eth(void) { return (int)nw_arg("nw_eapol_eth", 0); }
/* tools/mk-ath12k.sh 11z (2026-11-11): nw_key_hold = ms from message 4 to the key install; nw_key_stats=0 = no HTT stats before it */
int hakios_dada_wifi_key_hold(void);
int hakios_dada_wifi_key_hold(void) { return (int)nw_arg("nw_key_hold", 0); }
int hakios_dada_wifi_key_stats(void);
int hakios_dada_wifi_key_stats(void) { return (int)nw_arg("nw_key_stats", 1); }
/* tools/mk-ath12k.sh 12a (2026-11-11): nw_fixrate = WMI fixed rate code for every vdev (3 = OFDM 6M), -1 = none */
int hakios_dada_wifi_fixrate(void);
int hakios_dada_wifi_fixrate(void) { return (int)nw_arg("nw_fixrate", -1); }
/* tools/mk-ath12k.sh 12b (2026-11-12): nw_iova = TX payload alignment mask (127 = 128 bytes, as the WCN7850), 0 = none */
int hakios_dada_wifi_iova(void);
int hakios_dada_wifi_iova(void) { return (int)nw_arg("nw_iova", 0); }
/* tools/mk-ath12k.sh 12c (2026-11-12): nw_m80211 bit 0 = the AP's sta for every frame of iOS, bit 1 = queue mapping 2 */
int hakios_dada_wifi_m80211(void);
int hakios_dada_wifi_m80211(void) { return (int)nw_arg("nw_m80211", 0); }
/* tools/mk-ath12k.sh 12d (2026-11-12): nw_noreoq=1 = no receive reorder queues for the peer */
int hakios_dada_wifi_noreoq(void);
int hakios_dada_wifi_noreoq(void) { return (int)nw_arg("nw_noreoq", 0); }
/* tools/mk-ath12k.sh 12e (2026-11-12): nw_caps = limits on the advertised capabilities (1 no VHT, 2 legacy, 4 one stream, 8 no beamforming) */
int hakios_dada_wifi_caps(void);
int hakios_dada_wifi_caps(void) { return (int)nw_arg("nw_caps", 0); }
/* tools/mk-ath12k.sh 12f (2026-11-12): nw_chain = the TX and RX chain masks at start (0 = the radio's own) */
int hakios_dada_wifi_chain(void);
int hakios_dada_wifi_chain(void) { return (int)nw_arg("nw_chain", 0); }
/*
 * tools/mk-ath12k.sh 13a (2026-11-25): nw_mac = what cfg80211 / mac80211 give the driver and the runtime's stand-ins left at zero:
 * 1 the channels' regulatory power (it was 0 dBm: the firmware's own log of 16.5's joins says "final_pwr 0xfffffff4", -12 quarter
 * dB a chain, where Android's says +17 dBm) and radar flags, 2 the RTS threshold (0: RTS before every frame), 4 the listen interval
 * (0), 8 the WMM element; off by default: 16 no beamforming (TXBF 0), 32 Linux's receive ring sizes. nw_mac=0: as 16.5 had it.
 * nw_regpw = the most dBm (20: what Android tells the firmware).
 */
int hakios_dada_wifi_mac(void);
int hakios_dada_wifi_mac(void) { static int v = -1; if (v < 0) { v = (int)nw_arg("nw_mac", 15); } return v; }
int hakios_dada_wifi_regpw(void);
int hakios_dada_wifi_regpw(void) { uint32_t v = nw_arg("nw_regpw", 20); return v < 1 ? 1 : v > 20 ? 20 : (int)v; }
int hakios_dada_wifi_ba(void);
int hakios_dada_wifi_ba(void) { return (int)nw_arg("nw_ba", 1); }
int hakios_dada_wifi_reoq_v2(void);
int hakios_dada_wifi_reoq_v2(void) { return (int)nw_arg("nw_reoqv2", 2); }   /* 0: 0x6013; 1: 0x6026 always (hung the join); 2: 0x6026 for BA updates */
int hakios_dada_wifi_rddm(void);
int hakios_dada_wifi_rddm(void) { return (int)nw_arg("nw_rddm", 1); }   /* tools/mk-ath12k.sh 11n: the RAM dump at the first wedge */
/*
 * tools/mk-ath12k.sh 11h / 13b: the WMI commands the driver sends and (start-up record, nw_wmidump=2) the QMI messages both ways.
 * (2026-11-28 fix) Kept RAW -- a header and the first bytes -- and made into text only by nw_wmi_rec_dump on the pin thread: the
 * runtime's thread has XNU's 16 KB kernel stack and its waits pump nested work up to 16 deep, so nothing is formatted there.
 */
struct nw_rec_hdr {
	uint8_t kind;           /* 0 WMI, 1 QMI */
	uint8_t dir;            /* QMI: 0 to the firmware, 1 from it */
	uint16_t kept;          /* bytes kept after the header */
	uint32_t id, len, ms, type;
};
static void
nw_rec_put(uint8_t kind, uint8_t dir, uint32_t type, uint32_t id, const void *data, uint32_t len, uint32_t most)
{
	struct nw_rec_hdr h;
	uint32_t at = nw_wmi_rec_at, kept = data == NULL ? 0 : len < most ? len : most;
	uint32_t need = (uint32_t)sizeof(h) + ((kept + 3) & ~3u);

	if (at + need > NW_WMI_REC) {
		return;
	}
	h.kind = kind;
	h.dir = dir;
	h.kept = (uint16_t)kept;
	h.id = id;
	h.len = len;
	h.ms = (uint32_t)b_now_ms();
	h.type = type;
	memcpy(nw_wmi_rec + at, &h, sizeof(h));
	if (kept != 0) {
		memcpy(nw_wmi_rec + at + sizeof(h), data, kept);
	}
	nw_wmi_rec_at = at + need;
	nw_wmi_rec_n++;
}

void hakios_dada_wifi_wmi_tx(uint32_t id, const void *data, uint32_t len);
void
hakios_dada_wifi_wmi_tx(uint32_t id, const void *data, uint32_t len)
{
	static int dump_arg = -1;

	if (!nw_wmi_rec_on) {
		return;
	}
	if (dump_arg < 0) {
		dump_arg = (int)nw_arg("nw_wmidump", 1);
	}
	if (dump_arg != 0) {
		nw_rec_put(0, 0, 0, id, data, len, 768);        /* (768 bytes: as much as Android's capture holds) */
	}
}

/* of a QMI message longer than 1 KB (BDF / M3 / QDSS pieces) only the first 32 bytes, else the first 256 */
void hakios_dada_wifi_qmi_tx(uint32_t dir, uint32_t type, uint32_t msg_id, const void *data, uint32_t len);
void
hakios_dada_wifi_qmi_tx(uint32_t dir, uint32_t type, uint32_t msg_id, const void *data, uint32_t len)
{
	if (nw_wmi_rec_on && nw_wmi_rec_start) {
		nw_rec_put(1, (uint8_t)dir, type, msg_id, data, len, len > 1024 ? 32 : 256);
	}
}

/* the kept records into the loader's log, as "wmi: N id=0x.. len=.." / "qmi: N ..." lines and 16 words to a line (pin thread) */
static void
nw_wmi_rec_dump(void)
{
	uint32_t end, at = 0, n = 0;
	char line[200];

	nw_wmi_rec_on = false;
	end = nw_wmi_rec_at;
	nw_note("nw: ---- %u WMI%s commands since %s ----\n", nw_wmi_rec_n, nw_wmi_rec_start ? " / QMI" : "",
	    nw_wmi_rec_start ? "the firmware's start (nw_wmidump=2)" : "the join");
	while (at + sizeof(struct nw_rec_hdr) <= end) {
		struct nw_rec_hdr h;
		const uint8_t *b;
		uint32_t words, need;

		memcpy(&h, nw_wmi_rec + at, sizeof(h));
		need = (uint32_t)sizeof(h) + ((h.kept + 3u) & ~3u);
		if (h.kind > 1 || h.kept > 768 || at + need > end) {
			nw_note("nw: (record %u at %u unreadable: the rest left out)\n", n + 1, at);
			break;
		}
		b = (const uint8_t *)nw_wmi_rec + at + sizeof(h);
		n++;
		if (h.kind == 0) {
			if (nw_wmi_rec_start) {
				snprintf(line, sizeof(line), "wmi: %u id=0x%x len=%u [%u]\n", n, h.id, h.len, h.ms);
			} else {
				snprintf(line, sizeof(line), "wmi: %u id=0x%x len=%u\n", n, h.id, h.len);
			}
		} else {
			snprintf(line, sizeof(line), "qmi: %u %s type %u id=0x%x len=%u [%u]\n", n, h.dir ? "from-fw" : "to-fw", h.type,
			    h.id, h.len, h.ms);
		}
		loader_log_line(line);
		words = (h.kept + 3) / 4;
		for (uint32_t w0 = 0; w0 < words; w0 += 16) {
			int o = snprintf(line, sizeof(line), "%s   %u+%u", h.kind == 0 ? "wmi:" : "qmi:", n, w0);

			for (uint32_t w = w0; w < words && w < w0 + 16 && o > 0 && o < (int)sizeof(line) - 12; w++) {
				uint32_t v = 0;

				for (uint32_t k = 0; k < 4 && 4 * w + k < h.kept; k++) {
					v |= (uint32_t)b[4 * w + k] << (8 * k);
				}
				o += snprintf(line + o, sizeof(line) - (size_t)o, " %x", v);
			}
			snprintf(line + o, sizeof(line) - (size_t)o, "\n");
			loader_log_line(line);
		}
		at += need;
	}
	nw_note("nw: ---- end of the WMI commands ----\n");
}
int hakios_dada_wifi_sol_crash(void) { return 0; }
/*
 * The calibration's power cycle cold, as Android's (WLAN_EN down, the supplies cut, the link trained again; cnss2's IPC log shows
 * it): boot-arg nw_cbccold=N, as dada's dadawifi_cbccold: 1 = the cycle before the driver's power-down (use with nw_skipreset=1),
 * 2 = after it, 3 = 3 s after OFF then the cycle, 4 = after the firmware's own dump begins.
 */
int
hakios_dada_wifi_cbc_cold(void)
{
	static uint32_t on = 0xffffffffu;

	if (on == 0xffffffffu) {
		on = 0;
		(void)PE_parse_boot_argn("nw_cbccold", &on, sizeof(on));
		if (on) {
			say("the calibration's power cycle will be cold (nw_cbccold=%u)\n", on);
		}
	}
	return (int)on;
}
int hakios_dada_wifi_rddm_seen(uint64_t since) { (void)since; return 0; }
int hakios_dada_wifi_no_cbc(void) { return 0; }
void hakios_dada_wifi_settle(void) { uint32_t ms = nw_arg("nw_settle", 0); if (ms) { delay_for_interval(ms, NSEC_PER_MSEC); } }
/* a cold power cycle just happened: the driver's next MHI reset of the chip may be skipped (boot-arg nw_skipreset=1; dada's dadawifi_skipreset) */
static volatile int nw_just_cycled;

int
hakios_dada_wifi_just_cycled(void)
{
	int was = nw_just_cycled;
	uint32_t want = 0;

	(void)PE_parse_boot_argn("nw_skipreset", &want, sizeof(want));
	nw_just_cycled = 0;
	if (was && want) {
		say("MHI reset skipped: the chip was just power-cycled\n");
		return 1;
	}
	return 0;
}
static volatile int nw_just_cycled;

void
hakios_dada_wifi_cycle(void)
{
	extern bool hakios_pcie_radio_cycle(void);
	static uint32_t cycles, allowed = 0xffffffffu;

	/*
	 * The first cycle is the calibration's (nw_cbccold=1); the later ones are the stuck detector's restarts, which on the other port
	 * took the whole SoC down about half of the time (a link that drops under DMA): not done unless boot-arg nw_cycles=N allows them.
	 */
	if (allowed == 0xffffffffu) {
		allowed = 1;
		(void)PE_parse_boot_argn("nw_cycles", &allowed, sizeof(allowed));
	}
	if (cycles++ >= allowed) {
		say("a power cycle was asked (%u): not done (boot-arg nw_cycles=%u)\n", cycles, allowed);
		return;
	}
	say("the chip is power-cycled (the runtime asked)\n");
	if (hakios_pcie_radio_cycle()) {
		uint32_t ctl = 0;

		/* the chip's configuration space is at its defaults again: the PCIe device control's maximum read request size cleared as at
		 * the driver's probe ("pci: device control 2810 -> 0810") -- at 512 bytes the boot ROM's image reads came back short (and
		 * dada's own cycle does this too) */
		if (b_cfg_read((int)0x80000008, 2, &ctl) == 0) {
			(void)b_cfg_write((int)0x80000008, 2, ctl & ~0x7000u);
			say("device control %#x -> %#x after the cycle\n", ctl, ctl & ~0x7000u);
		}
		nw_msi_replay();
		nw_just_cycled = 1;
		say("the power cycle returns: the chip is back\n");
		/* 2026-11-09: BT_EN went down with it (hakios.pcie.c, nw_btcycle): Bluetooth's half and the PERI core's patch, again,
		 * before the Wi-Fi firmware is loaded */
		{
			uint32_t btcycle = 0;   /* default OFF since 18:45: 14 real cycles, the Wi-Fi firmware never came back, BT crashed throughout */

			PE_parse_boot_argn("nw_btcycle", &btcycle, sizeof(btcycle));
			if (btcycle) {
				uint64_t t0 = b_now_ms();
				bool back = hakios_bt_recycle();

				nw_note("nw: restart %u: chip fully power-cycled; Bluetooth + PERI patch %s (%llu ms)\n", cycles,
				    back ? "brought back" : "NOT brought back", (unsigned long long)(b_now_ms() - t0));
			}
		}
	} else {
		say("the power cycle FAILED\n");
	}
}
void hakios_dada_wifi_note(const char *what) { say("note: %s\n", what); }
/* Android's cnss2 sends 0x46 (its IPC log: "Sending feature list 0x46"); the driver's own is 0x40 */
uint64_t hakios_dada_wifi_features(uint64_t own) { (void)own; return nw_arg("nw_features", 0x46); }

/* ---- events: logged, and with nw_ios=1 handed to iOS's side (the end of this file) --------------------------- */

bool hakios_nw_ios(void);
static void nw_ios_scan_done(void);
static void nw_ios_connect_done(int result);
static void nw_ios_link_lost(int reason);
static void nw_ios_pump(void);

static void
ev_scan_done(void)
{
	say("scan done: %d networks\n", nw_wifi_bss_count());
	nw_ios_scan_done();
}

/*
 * Join test (2026-11-05, boot-args nw_ssid=NAME nw_pass=PASSWORD; the password goes to the run log with the boot-args): after the scan the
 * driver thread joins; on success a DHCP exchange, an ARP request for the router and one ping, each said in the log ("nw: net: ...").
 * No iOS network stack involved: frames are built here and handed to nw_wifi_tx(); ev_rx() reads what comes back.
 */
struct nw_wifi_status_g { uint32_t state; int32_t result; uint8_t bssid[6]; uint8_t ssid_len; uint8_t ssid[32]; uint32_t freq_mhz; int8_t signal_dbm; uint8_t mac[6]; uint32_t channels; };
int nw_wifi_connect(const uint8_t *ssid, size_t len, const uint8_t *bssid, const char *pass, size_t plen);
int nw_wifi_tx(const uint8_t *eth, size_t len);
void nw_wifi_disconnect(void);
void nw_wifi_status_get(struct nw_wifi_status_g *st);
__attribute__((weak)) int
nw_wifi_connect(__unused const uint8_t *ssid, __unused size_t len, __unused const uint8_t *bssid, __unused const char *pass,
    __unused size_t plen)
{
	return ENXIO;
}
__attribute__((weak)) int nw_wifi_tx(__unused const uint8_t *eth, __unused size_t len) { return ENXIO; }
__attribute__((weak)) void nw_wifi_disconnect(void) { }
__attribute__((weak)) void nw_wifi_status_get(struct nw_wifi_status_g *st) { bzero(st, sizeof(*st)); }

static uint8_t net_mac[6], net_gwmac[6];
static uint8_t net_ip[4], net_srv[4], net_gw[4], net_mask[4], net_dns[4];
static const uint32_t net_xid = 0x5a6b7c8d;
static uint32_t net_rx_frames, net_rx_arp, net_rx_ip, net_stage;      /* stage: 1 discover sent, 2 request sent, 3 have an address, 4 gateway known */

static uint16_t
net_csum(const uint8_t *p, size_t n)
{
	uint32_t sum = 0;

	for (size_t i = 0; i + 1 < n; i += 2) {
		sum += (uint32_t)(p[i] << 8 | p[i + 1]);
	}
	if (n & 1) {
		sum += (uint32_t)(p[n - 1] << 8);
	}
	while (sum >> 16) {
		sum = (sum & 0xffff) + (sum >> 16);
	}
	return (uint16_t)~sum;
}

static void
net_eth_ip(uint8_t *f, const uint8_t *dmac, const uint8_t *sip, const uint8_t *dip, uint8_t proto, uint16_t paylen)
{
	uint16_t total = (uint16_t)(20 + paylen);

	memcpy(f, dmac, 6);
	memcpy(f + 6, net_mac, 6);
	f[12] = 0x08;
	f[13] = 0x00;
	f[14] = 0x45;
	f[15] = 0;
	f[16] = (uint8_t)(total >> 8);
	f[17] = (uint8_t)total;
	f[18] = f[19] = 0;
	f[20] = 0x40;
	f[21] = 0;
	f[22] = 64;
	f[23] = proto;
	f[24] = f[25] = 0;
	memcpy(f + 26, sip, 4);
	memcpy(f + 30, dip, 4);
	{
		uint16_t c = net_csum(f + 14, 20);

		f[24] = (uint8_t)(c >> 8);
		f[25] = (uint8_t)c;
	}
}

static void
net_dhcp(uint8_t type)
{
	static uint8_t f[400];
	static const uint8_t bcast[6] = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff }, zero[4] = { 0, 0, 0, 0 }, ones[4] = { 255, 255, 255, 255 };
	uint8_t *b = f + 14 + 20 + 8, *o;
	uint16_t udp;

	memset(f, 0, sizeof(f));
	b[0] = 1;
	b[1] = 1;
	b[2] = 6;
	b[4] = (uint8_t)(net_xid >> 24);
	b[5] = (uint8_t)(net_xid >> 16);
	b[6] = (uint8_t)(net_xid >> 8);
	b[7] = (uint8_t)net_xid;
	b[10] = 0x80;           /* broadcast flag */
	memcpy(b + 28, net_mac, 6);
	b[236] = 0x63;
	b[237] = 0x82;
	b[238] = 0x53;
	b[239] = 0x63;
	o = b + 240;
	*o++ = 53;
	*o++ = 1;
	*o++ = type;
	if (type == 3) {
		*o++ = 50;
		*o++ = 4;
		memcpy(o, net_ip, 4);
		o += 4;
		*o++ = 54;
		*o++ = 4;
		memcpy(o, net_srv, 4);
		o += 4;
	}
	*o++ = 55;
	*o++ = 3;
	*o++ = 1;
	*o++ = 3;
	*o++ = 6;
	*o++ = 255;
	udp = (uint16_t)(8 + (o - b));
	net_eth_ip(f, bcast, zero, ones, 17, udp);
	f[34] = 0;
	f[35] = 68;
	f[36] = 0;
	f[37] = 67;
	f[38] = (uint8_t)(udp >> 8);
	f[39] = (uint8_t)udp;
	f[40] = f[41] = 0;
	(void)nw_wifi_tx(f, (size_t)(14 + 20 + udp));
}

static void
net_arp_request(const uint8_t *target)
{
	static const uint8_t bcast[6] = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff };
	uint8_t f[42];

	memset(f, 0, sizeof(f));
	memcpy(f, bcast, 6);
	memcpy(f + 6, net_mac, 6);
	f[12] = 0x08;
	f[13] = 0x06;
	f[15] = 1;
	f[16] = 0x08;
	f[18] = 6;
	f[19] = 4;
	f[21] = 1;
	memcpy(f + 22, net_mac, 6);
	memcpy(f + 28, net_ip, 4);
	memcpy(f + 38, target, 4);
	(void)nw_wifi_tx(f, sizeof(f));
}

static void
net_ping(const uint8_t *mac, const uint8_t *ip, uint16_t seq)
{
	uint8_t f[14 + 20 + 8 + 32];

	memset(f, 0, sizeof(f));
	net_eth_ip(f, mac, net_ip, ip, 1, 8 + 32);
	f[34] = 8;
	f[38] = 0x12;
	f[39] = 0x34;
	f[40] = (uint8_t)(seq >> 8);
	f[41] = (uint8_t)seq;
	for (int i = 0; i < 32; i++) {
		f[42 + i] = (uint8_t)('a' + i % 26);
	}
	{
		uint16_t c = net_csum(f + 34, 8 + 32);

		f[36] = (uint8_t)(c >> 8);
		f[37] = (uint8_t)c;
	}
	(void)nw_wifi_tx(f, sizeof(f));
}

static void
ev_connect_done(int result)
{
	say("connect done: %d\n", result);
	if (hakios_nw_ios()) {
		nw_ios_connect_done(result);
		return;
	}
	if (result == 0 && nw_runtime_present()) {
		struct nw_wifi_status_g st;

		memset(&st, 0, sizeof(st));
		nw_wifi_status_get(&st);
		memcpy(net_mac, st.mac, 6);
		say("net: joined %.*s on %u MHz, %d dBm, our MAC %02x:%02x:%02x:%02x:%02x:%02x\n", st.ssid_len, (const char *)st.ssid, st.freq_mhz,
		    st.signal_dbm, net_mac[0], net_mac[1], net_mac[2], net_mac[3], net_mac[4], net_mac[5]);
		net_stage = 1;
		net_dhcp(1);
	}
}

static void
ev_link_lost(int reason)
{
	say("link lost: %d\n", reason);
	nw_ios_link_lost(reason);
}

static volatile uint32_t nw_life_unicast;      /* (2026-11-25) frames to us alone since the connection came up */

static void
ev_rx(const uint8_t *eth, size_t len)
{
	uint16_t type;

	if (len >= 14 && (eth[0] & 1) == 0) {
		nw_life_unicast++;
	}

	net_rx_frames++;
	if (hakios_nw_ios()) {
		if (len >= 14 && len <= HAKIOS_NET_FRAME_MAX) {
			nw_rx_to_ios++;
			if (nw_rx_to_ios <= 96) {	/* (2026-11-12) the first 96 frames handed to iOS */
				nw_note("nw: rx %u at [%llu]: to %02x:%02x:%02x:%02x:%02x:%02x from %02x:%02x:%02x:%02x:%02x:%02x type %02x%02x, %u bytes\n",
				    nw_rx_to_ios, (unsigned long long)b_now_ms(), eth[0], eth[1], eth[2], eth[3], eth[4], eth[5],
				    eth[6], eth[7], eth[8], eth[9], eth[10], eth[11], eth[12], eth[13], (unsigned)len);
			}
			hakios_net_input(eth, len);       /* en0: iOS's network stack */
		}
		return;
	}
	if (len < 14) {
		return;
	}
	type = (uint16_t)(eth[12] << 8 | eth[13]);
	if (type == 0x0806 && len >= 42) {
		net_rx_arp++;
		if (eth[21] == 2 && net_stage >= 3 && memcmp(eth + 28, net_gw, 4) == 0 && net_stage < 4) {
			memcpy(net_gwmac, eth + 22, 6);
			net_stage = 4;
			say("net: ARP: the router %u.%u.%u.%u is at %02x:%02x:%02x:%02x:%02x:%02x\n", net_gw[0], net_gw[1], net_gw[2], net_gw[3],
			    net_gwmac[0], net_gwmac[1], net_gwmac[2], net_gwmac[3], net_gwmac[4], net_gwmac[5]);
			net_ping(net_gwmac, net_gw, 1);
		}
		return;
	}
	if (type != 0x0800 || len < 34) {
		return;
	}
	net_rx_ip++;
	{
		size_t ihl = (size_t)(eth[14] & 0xf) * 4;
		uint8_t proto = eth[23];

		if (proto == 1 && len >= 14 + ihl + 8 && eth[14 + ihl] == 0) {
			say("net: PING REPLY from %u.%u.%u.%u (%zu bytes)\n", eth[26], eth[27], eth[28], eth[29], len);
			return;
		}
		if (proto == 17 && len >= 14 + ihl + 8 + 240 && eth[14 + ihl] == 0 && eth[14 + ihl + 1] == 67) {
			const uint8_t *b = eth + 14 + ihl + 8;
			const uint8_t *o = b + 240, *end = eth + len;
			uint8_t mtype = 0;

			if (b[0] != 2 || b[4] != (uint8_t)(net_xid >> 24) || b[7] != (uint8_t)net_xid) {
				return;
			}
			while (o + 2 <= end && *o != 255) {
				if (*o == 0) {
					o++;
					continue;
				}
				if (o + 2 + o[1] > end) {
					break;
				}
				if (o[0] == 53) {
					mtype = o[2];
				} else if (o[0] == 54 && o[1] == 4) {
					memcpy(net_srv, o + 2, 4);
				} else if (o[0] == 3 && o[1] >= 4) {
					memcpy(net_gw, o + 2, 4);
				} else if (o[0] == 1 && o[1] == 4) {
					memcpy(net_mask, o + 2, 4);
				} else if (o[0] == 6 && o[1] >= 4) {
					memcpy(net_dns, o + 2, 4);
				}
				o += 2 + o[1];
			}
			memcpy(net_ip, b + 16, 4);
			if (mtype == 2 && net_stage == 1) {
				say("net: DHCP offer %u.%u.%u.%u from %u.%u.%u.%u\n", net_ip[0], net_ip[1], net_ip[2], net_ip[3], net_srv[0], net_srv[1],
				    net_srv[2], net_srv[3]);
				net_stage = 2;
				net_dhcp(3);
			} else if (mtype == 5 && net_stage == 2) {
				net_stage = 3;
				say("net: DHCP ACK: address %u.%u.%u.%u mask %u.%u.%u.%u router %u.%u.%u.%u dns %u.%u.%u.%u\n", net_ip[0], net_ip[1], net_ip[2],
				    net_ip[3], net_mask[0], net_mask[1], net_mask[2], net_mask[3], net_gw[0], net_gw[1], net_gw[2], net_gw[3], net_dns[0],
				    net_dns[1], net_dns[2], net_dns[3]);
				net_arp_request(net_gw);
			}
		}
	}
}

/* (2026-12-05) boot-arg nw_regwatch=MS: the chip's UMAC registers (build-regwatch.sh; fw-api hw/peach/v2), changes only */
/* generated by regpick.py from fw-api hw/peach/v2/wcss_seq_hwioreg_umac.h (2026-12-05) */
static const unsigned int nw_umac_regs[] = {
	0xa300a0,	/* UMAC_MXI_R0_MXI_NULL_REMAP_CFG_REG */
	0xa300d8,	/* UMAC_MXI_R0_WMAC_GXI_GXI_ZERO_ERR_STATS */
	0xa301c4,	/* UMAC_MXI_R0_GXI_TXN_HALT_ACK_CONFIG */
	0xa34040,	/* WBM_R0_SW_COOKIE_CFG0 */
	0xa34044,	/* WBM_R0_SW_COOKIE_CFG1 */
	0xa3407c,	/* WBM_R0_MISC_CONTROL */
	0xa34090,	/* WBM_R0_WBM_CFG_2 */
	0xa34094,	/* WBM_R0_SW_COOKIE_CONVERT_CFG */
	0xa34240,	/* WBM_R0_IDLE_LIST_CONTROL */
	0xa34244,	/* WBM_R0_IDLE_LIST_SIZE */
	0xa34260,	/* WBM_R0_SCATTERED_LINK_DESC_PTR_HEAD_INFO_IX0 */
	0xa34264,	/* WBM_R0_SCATTERED_LINK_DESC_PTR_HEAD_INFO_IX1 */
	0xa34270,	/* WBM_R0_SCATTERED_LINK_DESC_PTR_TAIL_INFO_IX0 */
	0xa34274,	/* WBM_R0_SCATTERED_LINK_DESC_PTR_TAIL_INFO_IX1 */
	0xa3427c,	/* WBM_R0_SCATTERED_LINK_DESC_PTR_HP */
	0xa34d4c,	/* WBM_R0_WBM_IDLE_LINK_RING_MISC */
	0xa35408,	/* WBM_R0_MULTI_SRNG_CONS_RING_MISC_COMMON */
	0xa3540c,	/* WBM_R0_MULTI_SRNG_CONS_RING_MISC_COMMON_EXT */
	0xa35410,	/* WBM_R0_MULTI_SRNG_PROD_RING_MISC_COMMON */
	0xa35414,	/* WBM_R0_MULTI_SRNG_PROD_RING_MISC_COMMON_EXT */
	0xa35418,	/* WBM_R0_LPM_FW_CTRL */
	0xa3541c,	/* WBM_R0_IDLE_SEQ_FIFO_CTRL */
	0xa36030,	/* WBM_R1_LPM_REQ_HANDLER_STATUS */
	0xa37010,	/* WBM_R2_SW_RELEASE_RING_HP */
	0xa370b8,	/* WBM_R2_WBM_IDLE_LINK_RING_HP */
	0xa370c8,	/* WBM_R2_WBM2SW0_RELEASE_RING_HP */
	0xa370d0,	/* WBM_R2_WBM2SW1_RELEASE_RING_HP */
	0xa38000,	/* REO_R0_GENERAL_ENABLE */
	0xa3800c,	/* REO_R0_DESTINATION_RING_CTRL_IX_2 */
	0xa38010,	/* REO_R0_DESTINATION_RING_CTRL_IX_3 */
	0xa38014,	/* REO_R0_DESTINATION_RING_CTRL_TID_BASED_IX_0 */
	0xa38018,	/* REO_R0_DESTINATION_RING_CTRL_TID_BASED_IX_1 */
	0xa3801c,	/* REO_R0_DESTINATION_RING_CTRL_TID_BASED_IX_2 */
	0xa38020,	/* REO_R0_DESTINATION_RING_CTRL_TID_BASED_IX_3 */
	0xa38038,	/* REO_R0_ERROR_DESTINATION_MAPPING_IX_0 */
	0xa3803c,	/* REO_R0_ERROR_DESTINATION_MAPPING_IX_1 */
	0xa38040,	/* REO_R0_ERROR_DESTINATION_MAPPING_TID_BASED_IX_0 */
	0xa38044,	/* REO_R0_ERROR_DESTINATION_MAPPING_TID_BASED_IX_1 */
	0xa38048,	/* REO_R0_RDI_CTRL_SEL_WITH_TID */
	0xa38068,	/* REO_R0_PN_IN_DEST */
	0xa3806c,	/* REO_R0_SW_COOKIE_CFG0 */
	0xa38070,	/* REO_R0_SW_COOKIE_CFG1 */
	0xa3850c,	/* REO_R0_REO2SW1_RING_STATUS */
	0xa38510,	/* REO_R0_REO2SW1_RING_MISC */
	0xa38550,	/* REO_R0_REO2SW1_RING_MSI1_DATA */
	0xa38560,	/* REO_R0_REO2SW1_RING_MSI2_DATA */
	0xa38574,	/* REO_R0_REO2SW1_RING_MISC_1 */
	0xa38b24,	/* REO_R0_MISC_CFG */
	0xa38b28,	/* REO_R0_MSDU_BUF_COUNT_CFG */
	0xa38b2c,	/* REO_R0_AGING_THRESHOLD_IX_0 */
	0xa38b30,	/* REO_R0_AGING_THRESHOLD_IX_1 */
	0xa38b34,	/* REO_R0_AGING_THRESHOLD_IX_2 */
	0xa38b38,	/* REO_R0_AGING_THRESHOLD_IX_3 */
	0xa38ba0,	/* REO_R0_MISC_CTL */
	0xa38d78,	/* REO_R0_REO_MULTI_SRNG_CONS_RING_MISC_COMMON */
	0xa38d7c,	/* REO_R0_REO_MULTI_SRNG_CONS_RING_MISC_COMMON_EXT */
	0xa38d80,	/* REO_R0_REO_MULTI_SRNG_PROD_RING_MISC_COMMON */
	0xa38d84,	/* REO_R0_REO_MULTI_SRNG_PROD_RING_MISC_COMMON_EXT */
	0xa38d88,	/* REO_R0_CREDIT */
	0xa38d8c,	/* REO_R0_CREDIT_AVAIL_RING_MASK */
	0xa38d90,	/* REO_R0_CREDIT_COUNTER_STATUS */
	0xa38dbc,	/* REO_R0_LPM_FW_CTRL */
	0xa3a054,	/* REO_R1_CACHE_CTL_DEBUG_OWNER_CHECK_ADDR_HIGH */
	0xa3a058,	/* REO_R1_CACHE_CTL_DEBUG_OWNER_CHECK_ADDR_LOW */
	0xa3a05c,	/* REO_R1_CACHE_CTL_DEBUG_CACHE_SNAPSHOT_ADDR_HIGH */
	0xa3a060,	/* REO_R1_CACHE_CTL_DEBUG_CACHE_SNAPSHOT_ADDR_LOW */
	0xa3a064,	/* REO_R1_CACHE_CTL_DEBUG_CACHE_SNAPSHOT_CAP_CONTROL */
	0xa3a0c0,	/* REO_R1_MISC_DEBUG_STATUS */
	0xa3a0c4,	/* REO_R1_DEBUG_COUNTER_MSDU_BUF_COUNT_EXCEEDED */
	0xa3a0cc,	/* REO_R1_LPM_REQ_HANDLER_STATUS */
	0xa3b020,	/* REO_R2_REO_CMD_RING_HP */
	0xa3b028,	/* REO_R2_SW2REO_RING_HP */
	0xa3b048,	/* REO_R2_REO2SW1_RING_HP */
	0xa3b04c,	/* REO_R2_REO2SW1_RING_TP */
	0xa3b050,	/* REO_R2_REO2SW2_RING_HP */
	0xa3b088,	/* REO_R2_REO2SW0_RING_HP */
	0xa3b0a8,	/* REO_R2_REO_STATUS_RING_HP */
	0xa3c3f4,	/* TQM_R0_TQM_MULTI_SRNG_PROD_RING_MISC_COMMON */
	0xa3c3f8,	/* TQM_R0_TQM_MULTI_SRNG_PROD_RING_MISC_COMMON_EXT */
	0xa3c3fc,	/* TQM_R0_TQM_MULTI_SRNG_CONS_RING_MISC_COMMON */
	0xa3c400,	/* TQM_R0_TQM_MULTI_SRNG_CONS_RING_MISC_COMMON_EXT */
	0xa3c480,	/* TQM_R0_LPM_FW_CTRL */
	0xa3c484,	/* TQM_R0_CLKGATE_CTRL_2 */
	0xa3c508,	/* TQM_R0_DROPPED_MSDU_COUNT_VDEV_ID_MISMATCH */
	0xa3c50c,	/* TQM_R0_DROPPED_MSDU_BYTE_COUNT_VDEV_ID_MISMATCH_0 */
	0xa3c510,	/* TQM_R0_DROPPED_MSDU_BYTE_COUNT_VDEV_ID_MISMATCH_1 */
	0xa3c51c,	/* TQM_R0_WATCHDOG_SRNG */
	0xa3e04c,	/* TQM_R1_CACHE_CTL_DEBUG_OWNER_CHECK_ADDR_HIGH */
	0xa3e050,	/* TQM_R1_CACHE_CTL_DEBUG_OWNER_CHECK_ADDR_LOW */
	0xa3e054,	/* TQM_R1_CACHE_CTL_DEBUG_CACHE_SNAPSHOT_ADDR_HIGH */
	0xa3e058,	/* TQM_R1_CACHE_CTL_DEBUG_CACHE_SNAPSHOT_ADDR_LOW */
	0xa3e05c,	/* TQM_R1_CACHE_CTL_DEBUG_CACHE_SNAPSHOT_CAP_CONTROL */
	0xa3e060,	/* TQM_R1_SW_CMD_PROCESSING */
	0xa3e064,	/* TQM_R1_ENT_CMD_PROCESSING */
	0xa3e068,	/* TQM_R1_HW_CMD_PROCESSING */
	0xa3e06c,	/* TQM_R1_DELAY_PROCESSING_STATUS */
	0xa3e070,	/* TQM_R1_TOTAL_TX_MPDU_COUNT */
	0xa3e074,	/* TQM_R1_TOTAL_ACKED_MPDU_COUNT */
	0xa3e078,	/* TQM_R1_LPM_REQ_HANDLER_STATUS */
	0xa40168,	/* UMCMN_R0_TX_TIMESTAMP_RESOLUTION_SELECT */
	0xa4016c,	/* UMCMN_R0_LPM_FW_CTRL */
	0xa40184,	/* UMCMN_R0_EVENT_MODE_SELECT */
	0xa40188,	/* UMCMN_R0_SIMULATED_WCSS_EVENT_BPGEN_CFG */
	0xa42010,	/* UMCMN_R1_LPM_REQ_HANDLER_STATUS */
	0xa44020,	/* TCL_R0_CONS_RING_CMN_CTRL_REG */
	0xa446c0,	/* TCL_R0_PCP_TID_MAP */
	0xa446e8,	/* TCL_R0_TID_MAP_PRTY */
	0xa448b4,	/* TCL_R0_CLKGATE_DISABLE2 */
	0xa44914,	/* TCL_R0_LPM_FW_CTRL */
	0xa44928,	/* TCL_R0_SW2TCL1_RING_MISC */
	0xa44968,	/* TCL_R0_SW2TCL1_RING_MSI1_DATA */
	0xa44edc,	/* TCL_R0_MULTI_SRNG_CONS_RING_MISC_COMMON */
	0xa44ee0,	/* TCL_R0_MULTI_SRNG_CONS_RING_MISC_COMMON_EXT */
	0xa44ee4,	/* TCL_R0_MULTI_SRNG_PROD_RING_MISC_COMMON */
	0xa44ee8,	/* TCL_R0_MULTI_SRNG_PROD_RING_MISC_COMMON_EXT */
	0xa45000,	/* TCL_R1_LPM_REQ_HANDLER_STATUS */
	0xa46000,	/* TCL_R2_SW2TCL1_RING_HP */
	0xa46004,	/* TCL_R2_SW2TCL1_RING_TP */
	0xa46008,	/* TCL_R2_SW2TCL2_RING_HP */
	0xa46028,	/* TCL_R2_SW2TCL_CREDIT_RING_HP */
	0xa46048,	/* TCL_R2_TCL_STATUS1_RING_HP */
};
#define NW_UMAC_N (sizeof(nw_umac_regs) / sizeof(nw_umac_regs[0]))
static uint32_t nw_rw_prev[NW_UMAC_N];
static bool nw_rw_have;
static void
nw_reg_watch(const char *why, bool only_changes)
{
	char line[220];
	int o, k = 0;

	o = snprintf(line, sizeof(line), "nw: reg %s [%llu]:", why, (unsigned long long)b_now_ms());
	for (unsigned i = 0; i < NW_UMAC_N; i++) {
		uint32_t v = nw_wifi_reg_read(nw_umac_regs[i]);

		if (only_changes && nw_rw_have && v == nw_rw_prev[i]) {
			continue;
		}
		nw_rw_prev[i] = v;
		o += snprintf(line + o, sizeof(line) - (size_t)o, " %x=%x", nw_umac_regs[i] & 0xfffffu, v);
		if (++k == 8) {
			nw_note("%s\n", line);
			o = snprintf(line, sizeof(line), "nw: reg %s +:", why);
			k = 0;
		}
	}
	if (k > 0) {
		nw_note("%s\n", line);
	}
	nw_root_note(why);	/* build-rootdbg.sh */
	nw_rw_have = true;
}

static const struct nw_wifi_events events = { ev_scan_done, ev_connect_done, ev_link_lost, ev_rx };

/* ---- the driver's thread ------------------------------------------------------------------------------- */

int
hakios_nw_start(void)
{
	static const struct lx_platform plat = {
		b_now_ms, b_sleep_ms, b_poll, b_log, b_halt, b_alloc, b_free,
		b_dma_alloc, b_dma_free, b_dma_map, b_dma_sync, b_fw_get,
	};
	static struct nw_board board;
	uint64_t bar_pa = 0, bar_size = 0;
	uint32_t cap, last_stage = 0xffffffffu, last_scans = 0xffffffffu, quiet = 0;
	bool scanned = false, crashed = false;
	uint64_t began;
	int r;

	if (!nw_runtime_present()) {
		say("the runtime's object is not in this kernel (kernel/build.sh links ath12k.o when it is there: PEACH_OBJECT)\n");
		return ENXIO;
	}
	uint32_t nw_stop_arg = nw_arg("nw_stop", 0);	/* (fix 2) */

	nw_note("nw: start: step 1 [%llu] (nw_stop=%u: 1 nothing touched, 2 link only, 3 stop at SOL fall 1, 4 at fall 2)\n",
	    (unsigned long long)b_now_ms(), nw_stop_arg);
	if (nw_stop_arg == 1) {
		nw_note("nw: nw_stop=1: the radio is not touched\n");
		return 0;
	}
	{
		/*
		 * The chip's PDC set up at the always-on processor as Android's cnss2 does for this phone (logs\android-ipc-cnss.txt:
		 * cnss_aop_update_mode, then cnss_aop_ol_cpr_cfg_setup): the L3K1 mode votes and each rail's voltage for when the chip
		 * raises it (S2J1 822, S1J1 802 -- the WLAN core --, S7F0 1314 and S8F0 1866 -- the RF supplies). With this runtime only
		 * Bluetooth's table (S2J1 876, hakios.bt.c) was ever sent; hakios.lx.c's copy is the old runtime's path. 2026-11-07, while
		 * the firmware hangs at radio work every 20-60 s in every kind of boot. boot-arg nw_pdc=0: not sent.
		 */
		extern bool hakios_sm8850_aop_send(const char *text);   /* (12377: board/sm8850_dsp.c) */
		uint32_t phone = 0, dsp = 0, modem = 0;

		/*
		 * (12377) the mailbox's doorbell is popsicle's only once adsp=1, mpss=1 / cell=1 or adsp_phone=2 said so
		 * (sm8850_dsp.c: else redwood's address -- a data abort): without one of them the PDC is not sent
		 */
		(void)PE_parse_boot_argn("adsp_phone", &phone, sizeof(phone));
		(void)PE_parse_boot_argn("adsp", &dsp, sizeof(dsp));
		if (!PE_parse_boot_argn("mpss", &modem, sizeof(modem)) || modem == 0) {
			(void)PE_parse_boot_argn("cell", &modem, sizeof(modem));
		}
		static const char *const pdc[] = {
			"{class: wlan_pdc, ss: rf, res: L3K1.m, enable: 1}",
			"{class: wlan_pdc, ss: rf, res: L3K1.m, dwnval: 2}",
			"{class: wlan_pdc, ss: rf, res: S2J1.v, upval: 822}",
			"{class: wlan_pdc, ss: bb, res: S1J1.v, upval: 802}",
			"{class: wlan_pdc, ss: rf, res: S7F0.v, upval: 1314}",
			"{class: wlan_pdc, ss: rf, res: S8F0.v, upval: 1866}",
		};

		if (nw_arg("nw_pdc", 1) != 0 && phone != 2 && dsp == 0 && modem == 0) {
			nw_note("nw: PDC not sent: the always-on processor's doorbell is not known without adsp_phone=2 (or adsp=1, cell=1)\n");
		} else if (nw_arg("nw_pdc", 1) != 0) {
			for (unsigned k = 0; k < sizeof(pdc) / sizeof(pdc[0]); k++) {
				bool taken = hakios_sm8850_aop_send(pdc[k]);

				say("PDC %s: %s\n", pdc[k], taken ? "taken" : "NOT TAKEN");
				nw_note("nw: PDC %s: %s\n", pdc[k], taken ? "taken" : "NOT TAKEN");
			}
		}
	}
	nw_note("nw: start: step 2 [%llu]: the radio's power and link (pcie.c)\n", (unsigned long long)b_now_ms());
	if (!hakios_pcie_radio_start()) {
		say("the radio does not come up\n");
		return EIO;
	}
	hakios_pcie_bar0(&bar_pa, &bar_size);
	if (bar_pa == 0) {
		say("no BAR0\n");
		return ENXIO;
	}
	board.bar = nw_map_registers(bar_pa, bar_size);
	board.bar_len = (size_t)bar_size;
	if (board.bar == NULL) {
		return ENOMEM;
	}
	{
		/* 2026-11-10: the sideband lines' watch and the WAKE# answer (above b_log) */
		thread_t pt;

		nw_pin_bar = (volatile uint8_t *)board.bar;
		nw_bar_len = board.bar_len;
		if (kernel_thread_start(nw_pin_thread, NULL, &pt) == KERN_SUCCESS) {
			thread_deallocate(pt);
		}
	}
	/* the capability list: the MSI capability (0x05) and the PCI Express capability (0x10) */
	cap = hakios_pcie_config_read(0x34, 1);
	for (int guard = 0; cap >= 0x40 && cap < 0x1000 && guard < 48; guard++) {
		uint32_t w = hakios_pcie_config_read(cap, 4);

		if ((w & 0xff) == 0x05) {
			board.msi_cap = (uint16_t)cap;
			nw_msi_cap = (uint16_t)cap;
		} else if ((w & 0xff) == 0x10) {
			pcie_cap = cap;
		}
		cap = (w >> 8) & 0xfc;
	}
	board.device_id = 0x110e;
	board.irq_base = 1;
	board.cfg_read = b_cfg_read;
	board.cfg_write = b_cfg_write;
	board.msi_target = b_msi_target;
	board.map_phys = b_map_phys;
	say("starting the runtime: BAR0 %#llx (%llu KiB), MSI capability %#x, PCIe capability %#x\n", bar_pa, bar_size >> 10,
	    board.msi_cap, pcie_cap);
	nw_note("nw: start: step 3 [%llu]: the link is up, BAR0 mapped; the runtime next\n", (unsigned long long)b_now_ms());
	if (nw_stop_arg == 2) {
		nw_note("nw: nw_stop=2: the runtime is not started\n");
		return 0;
	}
	nw_wifi_set_events(&events);
	r = nw_wifi_start(&plat, &board);
	nw_note("nw: start: step 4 [%llu]: the runtime's start returned %d\n", (unsigned long long)b_now_ms(), r);
	say("start returns %d (stage %u, last error %d)\n", r, nw_wifi_stats.stage, nw_wifi_stats.last_err);
	if (r != 0) {
		return r;
	}
	began = b_now_ms();
	/* boot-arg nw_return_s=N: N seconds on, back to the loader (so that the host can fetch the log of a run that holds on); for tests */
	uint32_t return_s = 0;

	(void)PE_parse_boot_argn("nw_return_s", &return_s, sizeof(return_s));
	for (uint64_t i = 0;; i++) {
		{	/* (WI-FI REDO fix 2) how far it got, for a host that fetches the log every few seconds; nw_stop=3/4 */
			static uint64_t alive_at;
			uint64_t now = b_now_ms();

			if (now - alive_at >= (now - began < 180000 ? 5000u : 60000u)) {
				alive_at = now;
				nw_note("nw: alive [%llu]: %llu s in, stage %u, last error %d, SOL falls %u, scans %u\n", (unsigned long long)now,
				    (unsigned long long)((now - began) / 1000), nw_wifi_stats.stage, nw_wifi_stats.last_err, nw_sol_falls,
				    nw_wifi_stats.scans);
				nw_smmu_note("alive", false);
				{ extern void hakios_pcie_revote(void); hakios_pcie_revote(); }	/* 12-05 pcie_revote=1 */
			}
			if ((nw_stop_arg == 3 && nw_sol_falls >= 1) || (nw_stop_arg == 4 && nw_sol_falls >= 2)) {
				nw_note("nw: nw_stop=%u: the runtime stops here (SOL falls %u)\n", nw_stop_arg, nw_sol_falls);
				return 0;
			}
		}
		int moved = nw_wifi_step();
		{	/* (2026-12-05) boot-arg nw_regwatch=MS: UMAC registers every MS ms for 20 s once joined (build-regwatch.sh) */
			static uint32_t rw_ms = 0xffffffffu;
			static uint64_t rw_at, rw_from;

			if (rw_ms == 0xffffffffu) {
				rw_ms = 0;
				(void)PE_parse_boot_argn("nw_regwatch", &rw_ms, sizeof(rw_ms));
			}
			if (rw_ms != 0 && nw_wifi_stats.stage >= 8 && nw_sol_falls < 2) {
				uint64_t rw_now = b_now_ms();

				if (rw_from == 0) {
					rw_from = rw_now;
				}
				if (rw_now - rw_from <= 20000 && rw_now - rw_at >= rw_ms) {
					rw_at = rw_now;
					nw_reg_watch(nw_rw_have ? "chg" : "all", true);
				}
			}
		}
		{	/* (2026-12-05) a WEDGE: connected, frames still go to the radio, nothing reaches iOS for 3 s -> its last log, once */
			static uint32_t w_rx, w_tx;
			static uint64_t w_at;
			static bool w_done;
			uint64_t w_now = b_now_ms();

			if (nw_wifi_stats.stage >= 8 && !w_done) {
				if (w_at == 0 || nw_rx_to_ios != w_rx) {
					w_rx = nw_rx_to_ios;
					w_tx = nw_tx_taken;
					w_at = w_now;
				} else if (w_now - w_at >= 3000 && nw_tx_taken - w_tx >= 10) {
					w_done = true;
					nw_note("nw: WEDGE at [%llu]: nothing to iOS for %llu ms while %u frames went to the radio (to iOS %u in all); "
					    "SOL falls %u, pins %#x\n", (unsigned long long)w_now, (unsigned long long)(w_now - w_at), nw_tx_taken - w_tx,
					    nw_rx_to_ios, nw_sol_falls, nw_pins_now);
					nw_aer_note("wedge", true);	/* build-aerw.sh: at a wedge again (firmware up, not a reset) */
					nw_smmu_note("wedge", true);	/* 12-05 */
					if (nw_sol_falls < 2) {
						nw_reg_watch("wedge", false);	/* build-regwatch.sh */
					}
				nw_diag_ram_dump();
				if (nw_arg("nw_wrddm", 1)) {	/* build-wrddm.sh: the RAM dump at the WEDGE (was only at failed starts) */
					nw_note("nw: WEDGE: crash look + RAM dump (nw_wrddm)\n");
					nw_wifi_crash_look();
					nw_note("nw: WEDGE: crash look done\n");
				}
				}
			}
		}

		nw_bw_check();          /* (12377) nw_bw=1: the capability and the rings, once the firmware is up */

		nw_ios_pump();          /* iOS's frames to send and its scan/join/leave requests, on this (the runtime's) thread */
		{
			/* boot-arg nw_rescan_s=N (tests, 2026-11-07): a scan every N s once the station is up, the load iOS's scans make */
			static uint32_t rescan_s = 0xffffffffu;
			static uint64_t rescan_at;

			if (rescan_s == 0xffffffffu) {
				rescan_s = 0;
				(void)PE_parse_boot_argn("nw_rescan_s", &rescan_s, sizeof(rescan_s));
			}
			if (rescan_s != 0 && nw_wifi_stats.stage >= 4 && b_now_ms() - rescan_at >= (uint64_t)rescan_s * 1000) {
				rescan_at = b_now_ms();
				(void)nw_wifi_scan(NULL, 0);
			}
		}

		if (return_s != 0 && b_now_ms() - began > (uint64_t)return_s * 1000) {
			extern void loader_return(void);

			say("back to the loader (nw_return_s=%u)\n", return_s);
			loader_return();
		}

		if (!moved) {
			delay_for_interval(2, NSEC_PER_MSEC);
			quiet++;
		} else {
			quiet = 0;
		}
		if (nw_wifi_stats.stage != last_stage || nw_wifi_stats.scans != last_scans || (quiet % 1500) == 1499) {
			say("stage %u, scans %u, networks %u, error %d; where %llu/%#llx depth %llu\n", nw_wifi_stats.stage,
			    nw_wifi_stats.scans, nw_wifi_stats.bss_seen, nw_wifi_stats.last_err, nw_wifi_where[0], nw_wifi_where[1],
			    nw_wifi_where[2]);
			last_stage = nw_wifi_stats.stage;
			last_scans = nw_wifi_stats.scans;
		}
		if (!crashed && nw_wifi_stats.stage < 4 && b_now_ms() - began > 20000) {
			uint32_t on = 0;

			crashed = true;
			{
				/* what the SMMU says of the radio's last blocked access, and the memory it has been given */
				uint32_t fsr = 0;
				uint64_t far = 0, lo = ~0ULL, hi = 0;
				int pieces = 0;

				hakios_pcie_dma_faults(&fsr, &far);
				say("SMMU: fault status %#x, address %#llx\n", fsr, far);
				for (int k = 0; k < LIVE; k++) {
					if (live[k].p != NULL && !live[k].free) {
						pieces++;
						if (live[k].bus < lo) {
							lo = live[k].bus;
						}
						if (live[k].bus + live[k].n > hi) {
							hi = live[k].bus + live[k].n;
						}
					}
				}
				say("SMMU: %d pieces mapped for the radio, from %#llx to %#llx\n", pieces, lo, hi);
			}
			if (PE_parse_boot_argn("nw_sol", &on, sizeof(on)) && on != 0) {
				sol_crash();
			} else {
				say("stuck at stage %u for 20 s (boot-arg nw_sol=1: make the firmware dump)\n", nw_wifi_stats.stage);
			}
		}
		/* once the station is up (stage 4 and over), one scan for all networks, and the list that comes of it */
		if (!scanned && radio_ready()) {
			scanned = true;
			say("the station is up: scanning\n");
			(void)nw_wifi_scan(NULL, 0);
		}
		/* boot-args nw_ssid / nw_pass: join once the first scan is done (the join test above) */
		{
			static bool join_asked;
			static char ssid[40], pass[72];

			if (!join_asked && !hakios_nw_ios() && scanned && nw_wifi_stats.scans > 0 && (i % 4000) == 2000) {
				join_asked = true;
				if (PE_parse_boot_argn("nw_ssid", ssid, sizeof(ssid)) && ssid[0] != 0 && nw_runtime_present()) {
					bool have_pass = PE_parse_boot_argn("nw_pass", pass, sizeof(pass)) && pass[0] != 0;

					say("joining %s (%s)\n", ssid, have_pass ? "with a password" : "open");
					(void)nw_wifi_connect((const uint8_t *)ssid, strlen(ssid), NULL, have_pass ? pass : NULL, have_pass ? strlen(pass) : 0);
				}
			}
		}
		/*
		 * every 20 s one status line into the loader's log: in an iOS boot iOS's own logging rolls any single line out of the log's ring
		 * within seconds, and this way any look at the log tells where the radio is (2026-11-07)
		 */
		{
			static uint64_t status_at;
			uint64_t now = b_now_ms();

			static uint64_t progress_at;
			static uint32_t progress_key, dumped_key;
			uint32_t key = nw_wifi_stats.stage * 1000003u + nw_restarts_seen * 1009u + nw_wifi_stats.scans;

			if (key != progress_key) {
				progress_key = key;
				progress_at = now;
			} else if (now - progress_at >= 60000 && dumped_key != key && nw_wifi_stats.bss_seen == 0) {
				dumped_key = key;
				nw_hist_dump("no progress for 60 s");
			}
			/*
			 * the restart loop's watchdog (2026-11-07): a restart that dies without a WMI command timeout (the chip's MHI start
			 * failing, "-108" at restart 26 of an iOS boot) never arms the runtime's stuck detector again, and the radio stayed down
			 * for good. Below "scanning" (stage 6) with nothing moving for 45 s: the detector armed by hand, a restart follows.
			 */
			{
				static uint64_t kicked_at;

				if (nw_wifi_stats.stage < 6 && now - progress_at >= 45000 && now - kicked_at >= 45000 &&
				    nw_runtime_present()) {
					kicked_at = now;
					nw_note("nw: watchdog: stage %u, nothing moving for %llu s: a restart is asked\n", nw_wifi_stats.stage,
					    (unsigned long long)((now - progress_at) / 1000));
					nw_wifi_restart_failed();
				}
			}
			{	/* (2026-11-12) connected and the firmware's log has stopped for 3 s without a SOL fall: its last lines */
				static uint32_t silent_dumped_at;
				uint64_t last = nw_diag_last_ms;

				if (nw_wifi_stats.stage >= 8 && last != 0 && b_now_ms() - last >= 3000 && silent_dumped_at != nw_diag_events) {
					silent_dumped_at = nw_diag_events;
					nw_diag_dump("silent", nw_arg_early("nw_diag_bytes", 12288));
					nw_ram_snap("silent");
				}
			}
			/*
			 * (2026-11-25) the second 16.5 never survived, in lines: at these times after "connected" (stage 8) what went both ways,
			 * how the frames sent ended (tx reasons: the first number is the acknowledged ones) and whether SOL is still high
			 */
			{
				static const uint32_t at[] = { 250, 500, 1000, 1500, 2000, 3000, 5000, 10000, 30000, 60000, 300000 };
				static uint64_t up_at;
				static unsigned next, joins;
				static uint32_t rx0, tx0;

				if (nw_wifi_stats.stage < 8) {
					if (up_at != 0) {
						nw_note("nw: life: join %u ended (or a scan began) %llu ms after \"connected\": %u frames to us alone, %u of iOS's sent since\n", joins,
						    (unsigned long long)(now - up_at), nw_life_unicast, nw_tx_taken - tx0);
					}
					up_at = 0;
				} else if (up_at == 0) {
					up_at = now;
					next = 0;
					joins++;
					nw_life_unicast = 0;
					rx0 = nw_rx_to_ios;
					tx0 = nw_tx_taken;
				} else if (next < sizeof(at) / sizeof(at[0]) && now - up_at >= at[next] && joins <= 6) {
					static char why[200];

					why[0] = 0;
					nw_wifi_tx_reasons(why, sizeof(why));
					nw_note("nw: life: join %u + %u ms: to iOS %u (to us alone %u), sent %u, %s; SOL %s%s\n", joins, at[next],
					    nw_rx_to_ios - rx0, nw_life_unicast, nw_tx_taken - tx0, why, (nw_pins_now & 16) ? "high" : "LOW",
					    at[next] == 3000 && (nw_pins_now & 16) && nw_life_unicast >= 10 ?
					    " -- PAST THE SECOND THE FIRMWARE DIED IN UNDER 16.5" : "");
					next++;
				}
			}
			if (now - status_at >= 20000) {
				status_at = now;
				nw_note("nw: status at %llu s: stage %u, restarts %u, scans %u, networks %u, last error %d\n",
				    (unsigned long long)((now - began) / 1000), nw_wifi_stats.stage, nw_restarts_seen, nw_wifi_stats.scans,
				    nw_wifi_stats.bss_seen, nw_wifi_stats.last_err);
				nw_note("nw:   pins %#x; changes wake# %u clkreq# %u sw_ctrl %u sw_ctrl_cx %u dev_sol %u; WAKE# %u, answered %u\n",
				    nw_pins_now, nw_pin_changes[0], nw_pin_changes[1], nw_pin_changes[2], nw_pin_changes[3], nw_pin_changes[4],
				    nw_wake_asserts, nw_wake_answers);
				nw_bw_status();
				if (nw_wifi_stats.stage >= 4) {
					static char rs[400];

					if (nw_runtime_present()) {
						nw_wifi_ring_state(rs, sizeof(rs));
						nw_note("nw:   rings %s\n", rs);
					}
				}
				if (nw_wifi_stats.stage >= 7) {
					static char why[200];

					why[0] = 0;
					if (nw_runtime_present()) {
						nw_wifi_tx_reasons(why, sizeof(why));
					}
					nw_note("nw:   data: iOS queued %u, to the radio %u (refused %u, last %d), not joined %u; to iOS %u; %s\n",
					    nw_tx_queued, nw_tx_taken, nw_tx_refused, nw_tx_last_refusal, nw_tx_notjoined, nw_rx_to_ios, why);
					{
						/* 2026-11-10: does the radio's DMA fault in the SMMU when the transmit ring stops being taken? */
						uint32_t fsr = 0;
						uint64_t far = 0;

						hakios_pcie_dma_faults(&fsr, &far);
						nw_note("nw:   smmu: fault status %#x, address %#llx\n", fsr, far);
					}
				}
			}
			/* once, 30 s after a join: the radio's own lines (the key handshake, the transmit results) into the log */
			if (nw_join_dump_at != 0 && now >= nw_join_dump_at) {
				nw_join_dump_at = 0;
				nw_wmi_rec_dump();
				nw_hist_dump("30 s after the join");
			}
		}
		static uint32_t listed_scans;   /* the list once per scan (and into the loader's log), not every 8 s (2026-11-07) */

		if (scanned && nw_wifi_stats.scans > 0 && nw_wifi_stats.scans != listed_scans && (i % 4000) == 3999) {
			int n = nw_wifi_bss_count();
			listed_scans = nw_wifi_stats.scans;
			nw_note("nw: scan %u heard %d networks\n", nw_wifi_stats.scans, n);

			for (int k = 0; k < n && k < 20; k++) {
				struct nw_bss_info *b = kalloc_type(struct nw_bss_info, Z_WAITOK | Z_ZERO);

				if (b != NULL) {
					if (nw_wifi_bss_get(k, b) == 0) {
						nw_note("nw: network %d: %.*s %u MHz %d dBm, elements %u bytes%s\n", k, b->ssid_len, (const char *)b->ssid,
						    b->freq_mhz, b->signal_dbm, b->ie_len, b->ie_len > sizeof(b->ie) ? " (CUT)" : "");
					}
					kfree_type(struct nw_bss_info, b);
				}
			}
		}
	}
	return 0;
}

/*
 * ---- iOS's Wi-Fi: the radio as en0 and as the station of sys/hakios.sta.h (boot-arg nw_ios=1: start-ios.ps1 -WiFi) ----------
 *
 * 2026-11-07. hakios_net_init() calls hakios_nw_ios_init() before the USB link's init: the radio's link takes en0 (wireless, so
 * hakios.net.c starts iOS's Wi-Fi service for it at once, as iOS's Wi-Fi side looks only once) long before the radio is up, and the
 * USB link goes to en2 (hakios.usbnet.c). The runtime is single-threaded (everything on the loop above): what iOS asks -- frames to
 * send, a scan, a join, a leave -- is queued here and done by nw_ios_pump() on the loop's thread; its events (scan done, connect done,
 * link lost, frames received: ev_* above) come back on that thread too. The station side's calls wait for their outcome, as
 * sys/hakios.sta.h wants (scan() returns when the scan is over, join() when frames can pass or it is known why not).
 */
static bool nw_ios_on, nw_ios_checked;

bool
hakios_nw_ios(void)
{
	if (!nw_ios_checked) {
		uint32_t v = 0;

		nw_ios_on = PE_parse_boot_argn("nw_ios", &v, sizeof(v)) && v != 0;
		nw_ios_checked = true;
	}
	return nw_ios_on;
}

static LCK_GRP_DECLARE(nw_ios_grp, "hakios-nw-ios");
static LCK_MTX_DECLARE(nw_ios_lock, &nw_ios_grp);

/* frames iOS sends, until the loop hands them to the runtime */
#define NW_IOS_TXQ 64
struct nw_ios_frame {
	uint16_t length;
	uint8_t bytes[HAKIOS_NET_FRAME_MAX];
};
static struct nw_ios_frame *txq;
static uint32_t txq_in, txq_out, tx_dropped;

/* one request at a time (the station side makes its calls one at a time) */
enum { RQ_SCAN = 1, RQ_JOIN, RQ_LEAVE };
enum { RQ_FREE, RQ_POSTED, RQ_RUNNING, RQ_DONE };
static struct {
	int kind, phase, result;
	uint64_t started;
	struct hakios_sta_scan scan;
	struct hakios_sta_join join;
} rq;

/* what the last scan heard, and the network joined */
#define NW_IOS_HEARD 48
static struct hakios_sta_bss heard[NW_IOS_HEARD];
static unsigned heard_count;
static uint64_t last_real_scan_ms;      /* when a scan last heard something (sta_scan's throttle) */
static struct hakios_sta_bss joined_bss;
static bool joined, pending_scan, pending_join;
static uint8_t ios_address[6] = { 0x20, 0x25, 0xcc, 0xac, 0xd0, 0xc9 };      /* replaced by fw/wlan_mac.bin's */

static bool
radio_ready(void)
{
	/*
	 * boot-arg nw_scan_wait_ms=N (2026-11-10): the station counts as ready only N ms after it came up (each restart again), so
	 * that the first scan -- the first vdev, the first RF power-up -- comes later. Every firmware death so far fell ~700 ms after
	 * the firmware started (SOL rose), within ms of that first vdev create: is it the radio work or the time (the chip's own)?
	 */
	static uint32_t wait = 0xffffffffu;
	static uint64_t up_since;

	if (wait == 0xffffffffu) {
		wait = 0;
		(void)PE_parse_boot_argn("nw_scan_wait_ms", &wait, sizeof(wait));
	}
	if (!nw_runtime_present() || nw_wifi_stats.stage < 4) {
		up_since = 0;
		return false;
	}
	if (up_since == 0) {
		up_since = b_now_ms();
		if (wait != 0) {
			nw_note("nw: the station is up; scans held for %u ms (nw_scan_wait_ms)\n", wait);
		}
	}
	return b_now_ms() - up_since >= wait;
}

/* with nw_ios_lock held */
static void
rq_finish(int result)
{
	if (rq.phase == RQ_RUNNING) {
		rq.result = result < 0 ? -result : result;
		rq.phase = RQ_DONE;
		wakeup(&rq);
	}
}

static int
ios_ask(int kind, const struct hakios_sta_scan *scan, const struct hakios_sta_join *join, unsigned timeout_s)
{
	int result;
	unsigned waited = 0;

	lck_mtx_lock(&nw_ios_lock);
	rq.kind = kind;
	rq.result = 0;
	if (scan != NULL) {
		rq.scan = *scan;
	}
	if (join != NULL) {
		rq.join = *join;
	}
	rq.phase = RQ_POSTED;
	while (rq.phase != RQ_DONE) {
		struct timespec second = { 1, 0 };

		(void)msleep(&rq, &nw_ios_lock, PZERO, "nw-ios", &second);
		if (rq.phase != RQ_DONE && ++waited >= timeout_s) {
			rq.phase = RQ_FREE;
			lck_mtx_unlock(&nw_ios_lock);
			nw_note("nw: ios: request %d: no outcome in %u s\n", kind, timeout_s);
			return ETIMEDOUT;
		}
	}
	result = rq.result;
	rq.phase = RQ_FREE;
	lck_mtx_unlock(&nw_ios_lock);
	return result;
}

static void
bss_from(struct hakios_sta_bss *out, const struct nw_bss_info *in)
{
	bzero(out, sizeof(*out));
	memcpy(out->bssid, in->bssid, 6);
	out->ssid_length = in->ssid_len > 32 ? 32 : in->ssid_len;
	memcpy(out->ssid, in->ssid, out->ssid_length);
	out->frequency = (uint16_t)in->freq_mhz;
	out->rssi = in->signal_dbm;
	out->beacon_interval = in->beacon_int;
	out->capability = in->caps;
	out->age_ms = in->age_ms;
	out->elements_length = in->ie_len > sizeof(in->ie) ? sizeof(in->ie) : in->ie_len;
	memcpy(out->elements, in->ie, out->elements_length);
	/*
	 * Only whole elements (2026-11-07): the runtime keeps 384 bytes of a beacon's elements, and a Wi-Fi 6/7 access point's are
	 * longer: the last one came cut, and iOS showed only the networks whose elements fit (2-3 of 16; the user's own, the strongest,
	 * never). Cut back to the last complete element: the early ones (SSID, rates, RSN) are what iOS needs.
	 */
	{
		unsigned at = 0;

		while (at + 2 <= out->elements_length && at + 2u + out->elements[at + 1] <= out->elements_length) {
			at += 2u + out->elements[at + 1];
		}
		out->elements_length = (uint16_t)at;
	}
}

/* ---- on the loop's thread ---- */

static void
nw_ios_scan_done(void)
{
	static struct nw_bss_info info;
	int n;

	if (!hakios_nw_ios()) {
		return;
	}
	n = nw_wifi_bss_count();
	lck_mtx_lock(&nw_ios_lock);
	heard_count = 0;
	for (int k = 0; k < n && heard_count < NW_IOS_HEARD; k++) {
		if (nw_wifi_bss_get(k, &info) == 0) {
			bss_from(&heard[heard_count++], &info);
		}
	}
	if (heard_count > 0) {
		last_real_scan_ms = b_now_ms();
	}
	if (pending_scan) {
		pending_scan = false;
		rq_finish(0);
	}
	lck_mtx_unlock(&nw_ios_lock);
	nw_note("nw: ios: a scan heard %u networks\n", heard_count);
	if (heard_count > 0 && nw_wmi_rec_start && nw_wmi_rec_on) {        /* WI-FI REDO: a start that worked, for the diff */
		nw_wmi_dump_asked = true;      /* (fix: written out by the pin thread, not on this one) */
	}
}

static void
nw_ios_connect_done(int result)
{
	lck_mtx_lock(&nw_ios_lock);
	if (result == 0) {
		joined = true;
		/*
		 * 2026-11-09: the access point the runtime REALLY joined (its BSSID: Zaka25 is heard on 2.4 and 5 GHz, and the first entry
		 * by name may be the other band), else the first by name as before
		 */
		{
			struct nw_wifi_status_g st;
			bool found = false;

			bzero(&st, sizeof(st));
			if (nw_runtime_present()) {
				nw_wifi_status_get(&st);
			}
			for (unsigned k = 0; k < heard_count && !found; k++) {
				if (memcmp(heard[k].bssid, st.bssid, 6) == 0) {
					joined_bss = heard[k];
					found = true;
				}
			}
			for (unsigned k = 0; k < heard_count && !found; k++) {
				if (heard[k].ssid_length == rq.join.ssid_length && memcmp(heard[k].ssid, rq.join.ssid, rq.join.ssid_length) == 0) {
					joined_bss = heard[k];
					found = true;
				}
			}
			if (st.freq_mhz != 0) {
				memcpy(joined_bss.bssid, st.bssid, 6);
				joined_bss.frequency = (uint16_t)st.freq_mhz;
			}
			if (st.signal_dbm != 0) {
				joined_bss.rssi = st.signal_dbm;
			}
		}
		nw_join_dump_at = b_now_ms() + 30000;
	}
	if (pending_join) {
		pending_join = false;
		rq_finish(result);
	}
	lck_mtx_unlock(&nw_ios_lock);
	nw_note("nw: ios: join of %.*s: %d (%u MHz, %d dBm told to iOS)\n", rq.join.ssid_length, (const char *)rq.join.ssid, result,
	    joined_bss.frequency, joined_bss.rssi);
	if (result == 0) {
		hakios_net_link_state(true);    /* en0 up: configd asks for an address by DHCP */
	}
}

static void
nw_ios_link_lost(int reason)
{
	bool was;

	if (!hakios_nw_ios()) {
		return;
	}
	lck_mtx_lock(&nw_ios_lock);
	was = joined;
	joined = false;
	lck_mtx_unlock(&nw_ios_lock);
	if (was) {
		nw_note("nw: ios: the network was lost (%d)\n", reason);
		hakios_net_link_state(false);
		hakios_sta_lost(ENETDOWN);
	}
}

static void
nw_ios_pump(void)
{
	int kind;

	if (!hakios_nw_ios() || txq == NULL) {
		return;
	}
	/* frames out */
	for (;;) {
		struct nw_ios_frame *f;

		lck_mtx_lock(&nw_ios_lock);
		if (txq_in == txq_out) {
			lck_mtx_unlock(&nw_ios_lock);
			break;
		}
		f = &txq[txq_out % NW_IOS_TXQ];
		lck_mtx_unlock(&nw_ios_lock);
		if (joined) {
			int r = nw_wifi_tx(f->bytes, f->length);

			if (r == 0) {
				nw_tx_taken++;
			} else {
				nw_tx_refused++;
				nw_tx_last_refusal = r;
			}
		} else {
			nw_tx_notjoined++;
		}
		lck_mtx_lock(&nw_ios_lock);
		txq_out++;
		lck_mtx_unlock(&nw_ios_lock);
	}
	/* a request */
	lck_mtx_lock(&nw_ios_lock);
	if (rq.phase == RQ_RUNNING && b_now_ms() - rq.started > 25000) {
		pending_scan = pending_join = false;
		rq_finish(ETIMEDOUT);
	}
	if (rq.phase != RQ_POSTED) {
		lck_mtx_unlock(&nw_ios_lock);
		return;
	}
	rq.phase = RQ_RUNNING;
	rq.started = b_now_ms();
	kind = rq.kind;
	if (kind != RQ_LEAVE && !radio_ready()) {
		rq_finish(ENETDOWN);           /* the radio is still coming up (its firmware's tries) */
		lck_mtx_unlock(&nw_ios_lock);
		return;
	}
	if (kind == RQ_SCAN) {
		struct hakios_sta_scan what = rq.scan;
		int r;

		pending_scan = true;
		lck_mtx_unlock(&nw_ios_lock);
		r = nw_wifi_scan(what.ssid_length ? what.ssid : NULL, what.ssid_length);
		if (r != 0) {
			lck_mtx_lock(&nw_ios_lock);
			pending_scan = false;
			rq_finish(r);
			lck_mtx_unlock(&nw_ios_lock);
		}
		return;
	}
	if (kind == RQ_JOIN) {
		struct hakios_sta_join what = rq.join;
		static const uint8_t none[6];
		int r;

		/*
		 * 2026-11-09: iOS joins (a saved network, and Settings' joins) with the KEY (PMK, 32 bytes), not the passphrase: it was
		 * refused here and Settings said "unable to join". The runtime takes a 64-hex-digit "passphrase" as the PMK itself
		 * (nw_sta.c), so the key is handed over that way.
		 */
		static const char hexdigit[] = "0123456789abcdef";
		char key_hex[65];
		const char *pass = (const char *)what.passphrase;
		size_t pass_length = what.passphrase_length;

		if (what.security == HAKIOS_STA_WPA2_PSK && what.passphrase_length == 0) {
			for (int i = 0; i < 32; i++) {
				key_hex[2 * i] = hexdigit[what.pmk[i] >> 4];
				key_hex[2 * i + 1] = hexdigit[what.pmk[i] & 0xf];
			}
			key_hex[64] = 0;
			pass = key_hex;
			pass_length = 64;
		}
		pending_join = true;
		if (nw_wmi_rec_n == 0) {
			if (!nw_wmi_rec_on) {   /* (WI-FI REDO: not the start-up's lines under the join's title) */
				nw_wmi_rec_at = 0;
				nw_wmi_rec_n = 0;
				nw_wmi_rec_start = false;
			}
			nw_wmi_rec_on = true;   /* (the first join of the boot: its WMI commands kept, mk-ath12k.sh 11h) */
		}
		lck_mtx_unlock(&nw_ios_lock);
		nw_note("nw: ios: joining %.*s (%s)\n", what.ssid_length, (const char *)what.ssid,
		    what.security == HAKIOS_STA_OPEN ? "open" : what.passphrase_length ? "WPA2, passphrase" : "WPA2, key from iOS");
		r = nw_wifi_connect(what.ssid, what.ssid_length, memcmp(what.bssid, none, 6) ? what.bssid : NULL,
		    what.security == HAKIOS_STA_OPEN ? NULL : pass, what.security == HAKIOS_STA_OPEN ? 0 : pass_length);
		memset_s(key_hex, sizeof(key_hex), 0, sizeof(key_hex));
		if (r != 0) {
			lck_mtx_lock(&nw_ios_lock);
			pending_join = false;
			rq_finish(r);
			lck_mtx_unlock(&nw_ios_lock);
		}
		return;
	}
	/* leave */
	lck_mtx_unlock(&nw_ios_lock);
	if (nw_runtime_present()) {
		nw_wifi_disconnect();
	}
	lck_mtx_lock(&nw_ios_lock);
	joined = false;
	rq_finish(0);
	lck_mtx_unlock(&nw_ios_lock);
	hakios_net_link_state(false);
}

/* ---- en0's link ---- */

static int nw_txcast_v = -1;	/* boot-arg nw_txcast (2026-11-12) */

static bool
ios_transmit(mbuf_t packet, size_t length)
{
	struct nw_ios_frame *f;

	if (txq == NULL || length > HAKIOS_NET_FRAME_MAX || !joined) {
		return false;
	}
	{	/* boot-arg nw_notx=1 (2026-11-11): nothing of iOS goes to the radio */
		static int notx = -1;
		static uint32_t unsent;

		if (notx < 0) {
			notx = (int)nw_arg("nw_notx", 0);
		}
		if (notx > 1) {		/* (2026-11-12) N >= 2: the first N - 1 frames go out */
			notx--;
		} else if (notx > 0) {
			unsent++;
			if ((unsent & (unsent - 1)) == 0) {
				nw_note("nw: nw_notx: %u frame(s) of iOS not sent\n", unsent);
			}
			return true;
		}
	}
	{	/* boot-arg nw_txmax=N (2026-11-12): frames of iOS longer than N bytes are not sent */
		static int txmax = -1;
		static uint32_t held;

		if (txmax < 0) {
			txmax = (int)nw_arg("nw_txmax", 0);
		}
		if (txmax > 0 && length > (size_t)txmax) {
			held++;
			if ((held & (held - 1)) == 0) {
				nw_note("nw: nw_txmax: %u frame(s) of iOS longer than %d bytes not sent (this one %u, at [%llu])\n", held, txmax,
				    (unsigned)length, (unsigned long long)b_now_ms());
			}
			return true;
		}
	}
	{	/* boot-arg nw_txcast=N (2026-11-12): 1 = iOS's unicast frames are not sent, 2 = its multicast ones are not */
		static uint32_t held;
		uint8_t d0;
		int txcast;

		if (nw_txcast_v < 0) {
			nw_txcast_v = (int)nw_arg("nw_txcast", 0);
		}
		txcast = nw_txcast_v;
		if (txcast > 0 && length >= 14 && mbuf_copydata(packet, 0, 1, &d0) == 0 &&
		    ((txcast == 1 && (d0 & 1) == 0) || (txcast == 2 && (d0 & 1) != 0))) {
			held++;
			if ((held & (held - 1)) == 0) {
				nw_note("nw: nw_txcast: %u %s frame(s) of iOS not sent (this one %u bytes, at [%llu])\n", held,
				    txcast == 1 ? "unicast" : "multicast", (unsigned)length, (unsigned long long)b_now_ms());
			}
			return true;
		}
	}
	{	/* (2026-11-12) the first 24 frames of iOS that go to the radio */
		static uint32_t shown;
		uint8_t h[14];

		if (shown < 24 && length >= 14 && mbuf_copydata(packet, 0, 14, h) == 0) {
			shown++;
			nw_note("nw: tx %u at [%llu]: to %02x:%02x:%02x:%02x:%02x:%02x type %02x%02x, %u bytes\n", shown,
			    (unsigned long long)b_now_ms(), h[0], h[1], h[2], h[3], h[4], h[5], h[12], h[13], (unsigned)length);
		}
	}
	lck_mtx_lock(&nw_ios_lock);
	if (txq_in - txq_out == NW_IOS_TXQ) {
		tx_dropped++;
		lck_mtx_unlock(&nw_ios_lock);
		return false;
	}
	f = &txq[txq_in % NW_IOS_TXQ];
	if (mbuf_copydata(packet, 0, length, f->bytes) != 0) {
		lck_mtx_unlock(&nw_ios_lock);
		return false;
	}
	if (nw_txcast_v == 3 && length >= 14 && (f->bytes[0] & 1) == 0) {	/* unicast: to nobody (02:00:00:00:00:01) */
		static uint32_t turned;

		f->bytes[0] = 0x02; f->bytes[1] = 0; f->bytes[2] = 0; f->bytes[3] = 0; f->bytes[4] = 0; f->bytes[5] = 0x01;
		turned++;
		if ((turned & (turned - 1)) == 0) {
			nw_note("nw: nw_txcast=3: %u unicast frame(s) of iOS sent to nobody (at [%llu])\n", turned,
			    (unsigned long long)b_now_ms());
		}
	}
	f->length = (uint16_t)length;
	txq_in++;
	nw_tx_queued++;
	lck_mtx_unlock(&nw_ios_lock);
	return true;
}

static struct hakios_net_link ios_link = {
	.name = "the phone's radio (ath12k)",
	.unit = 0,
	.wireless = true,
	.up = false,
	.transmit = ios_transmit,
};

/* ---- the station (on hakios.sta.c's thread) ---- */

static int
sta_power(bool on)
{
	if (!on && joined) {
		(void)ios_ask(RQ_LEAVE, NULL, NULL, 10);
	}
	return 0;
}

/*
 * Scans throttled (2026-11-07): the firmware hangs at radio work -- with a scan every 20 s it hung 5-6 times in 4 minutes in every
 * test boot, without them it stayed up (0 hangs after its first good scan, log 070019) -- and iOS's Wi-Fi side asks for a scan every
 * few tens of seconds. So a scan iOS asks for is a real one only if the last real one is older than nw_scan_min_s (default 300 s) or
 * heard nothing; otherwise it is answered with what that one heard (heard() below), as if it had just been made.
 */
static int
sta_scan(const struct hakios_sta_scan *what)
{
	uint32_t min_s = nw_arg("nw_scan_min_s", 300);
	int r;

	if (heard_count > 0 && last_real_scan_ms != 0 && b_now_ms() - last_real_scan_ms < (uint64_t)min_s * 1000) {
		return 0;
	}
	if (!radio_ready()) {
		return heard_count > 0 ? 0 : ENETDOWN;
	}
	r = ios_ask(RQ_SCAN, what, NULL, 20);
	if (r == 0 && heard_count > 0) {
		last_real_scan_ms = b_now_ms();
	}
	return r;
}

static void
sta_heard(void (*each)(const struct hakios_sta_bss *bss, void *context), void *context)
{
	static struct hakios_sta_bss copy;

	for (unsigned k = 0;; k++) {
		lck_mtx_lock(&nw_ios_lock);
		if (k >= heard_count) {
			lck_mtx_unlock(&nw_ios_lock);
			break;
		}
		copy = heard[k];
		lck_mtx_unlock(&nw_ios_lock);
		each(&copy, context);
	}
}

static int
sta_join(const struct hakios_sta_join *what)
{
	return radio_ready() ? ios_ask(RQ_JOIN, NULL, what, 30) : ENETDOWN;
}

static int
sta_leave(void)
{
	return ios_ask(RQ_LEAVE, NULL, NULL, 10);
}

static void
sta_state(struct hakios_sta_state *state)
{
	bzero(state, sizeof(*state));
	if (joined) {
		state->phase = HAKIOS_STA_JOINED;
		state->bss = joined_bss;
		if (state->bss.rssi == 0 || state->bss.rssi < -100) {
			state->bss.rssi = -65;  /* (never 0 dBm to iOS: a joined link with no reading said as fair, not as nothing) */
		}
	} else if (rq.phase == RQ_RUNNING && rq.kind == RQ_JOIN) {
		state->phase = HAKIOS_STA_JOINING;
	} else if (rq.phase == RQ_RUNNING && rq.kind == RQ_SCAN) {
		state->phase = HAKIOS_STA_SCANNING;
	} else {
		state->phase = HAKIOS_STA_IDLE;
	}
}

static unsigned
sta_channels(struct hakios_sta_channel *channels, unsigned most)
{
	static const uint16_t list[] = {
		2412, 2417, 2422, 2427, 2432, 2437, 2442, 2447, 2452, 2457, 2462, 2467, 2472,
		5180, 5200, 5220, 5240, 5260, 5280, 5300, 5320, 5500, 5520, 5540, 5560, 5580, 5600, 5620, 5640, 5660, 5680, 5700,
		5745, 5765, 5785, 5805, 5825,
	};
	unsigned n = 0;

	for (unsigned k = 0; k < sizeof(list) / sizeof(list[0]) && n < most; k++, n++) {
		channels[n].frequency = list[k];
		channels[n].flags = (list[k] >= 5260 && list[k] <= 5700) ? (HAKIOS_STA_CHANNEL_PASSIVE | HAKIOS_STA_CHANNEL_RADAR) : 0;
	}
	return n;
}

static struct hakios_sta_ops ios_station = {
	.power = sta_power,
	.scan = sta_scan,
	.heard = sta_heard,
	.join = sta_join,
	.leave = sta_leave,
	.state = sta_state,
	.channels = sta_channels,
};

/* the radio's address: Android's fw/wlan_mac.bin ("wlan0=2025ccacd0c9"), the one the runtime gives the radio too */
static void
read_address(void)
{
	extern const uint8_t *hakios_image_file(const char *dir, const char *name, uint64_t *size, int *disk_out);
	uint64_t size = 0;
	const uint8_t *file = hakios_nw_fw_file("fw", "wlan_mac.bin", &size, NULL);
	uint8_t mac[6];
	unsigned digits = 0;

	if (file == NULL) {
		return;
	}
	for (uint64_t k = 0; k < size && digits < 12; k++) {
		uint8_t c = file[k], v;

		if (c == '=') {
			digits = 0;
			continue;
		}
		if (c >= '0' && c <= '9') {
			v = c - '0';
		} else if ((c | 0x20) >= 'a' && (c | 0x20) <= 'f') {
			v = (c | 0x20) - 'a' + 10;
		} else {
			continue;
		}
		mac[digits / 2] = (uint8_t)((digits & 1) ? (mac[digits / 2] << 4 | v) : v);
		digits++;
	}
	if (digits == 12) {
		memcpy(ios_address, mac, 6);
	}
}

/*
 * The kernel's own join (boot-args nw_ssid=NAME nw_pass=PASSPHRASE with nw_ios=1; 2026-11-07, the user's request after a join from
 * Settings never reached the station): once the radio is up and a scan has heard something, a standing join through the station
 * side, as hakios.usbnet.c joins its one network -- so iOS's Wi-Fi side is told of it and configd asks for an address. Tried again
 * every 20 s while it does not hold, 10 times.
 */
extern kern_return_t thread_terminate(thread_t thread);

static void
ios_join_thread(__unused void *parameter, __unused wait_result_t result)
{
	static struct hakios_sta_join what;
	char ssid[40] = { 0 }, pass[72] = { 0 };

	(void)PE_parse_boot_argn("nw_ssid", ssid, sizeof(ssid));
	(void)PE_parse_boot_argn("nw_pass", pass, sizeof(pass));
	bzero(&what, sizeof(what));
	what.ssid_length = (uint8_t)strnlen(ssid, 32);
	memcpy(what.ssid, ssid, what.ssid_length);
	what.passphrase_length = (uint8_t)strnlen(pass, 63);
	memcpy(what.passphrase, pass, what.passphrase_length);
	what.security = what.passphrase_length ? HAKIOS_STA_WPA2_PSK : HAKIOS_STA_OPEN;
	bzero(pass, sizeof(pass));
	for (unsigned waited = 0; (!radio_ready() || heard_count == 0) && waited < 900; waited++) {
		delay_for_interval(1000, NSEC_PER_MSEC);
	}
	for (unsigned attempt = 1; attempt <= 10 && !joined; attempt++) {
		int error;
		bool found = false;

		/*
		 * the network heard first: a directed scan for it (not throttled) until a scan has it -- a join asked for while the list did
		 * not have it came back 1 at once (2026-11-07 08:3x: a partial 2.4 GHz scan without it)
		 */
		for (unsigned look = 0; look < 3 && !found; look++) {
			lck_mtx_lock(&nw_ios_lock);
			for (unsigned k = 0; k < heard_count && !found; k++) {
				found = heard[k].ssid_length == what.ssid_length && memcmp(heard[k].ssid, what.ssid, what.ssid_length) == 0;
			}
			lck_mtx_unlock(&nw_ios_lock);
			if (!found && radio_ready()) {
				struct hakios_sta_scan directed;

				bzero(&directed, sizeof(directed));
				memcpy(directed.ssid, what.ssid, what.ssid_length);
				directed.ssid_length = what.ssid_length;
				nw_note("nw: ios: %.*s not in the list: a directed scan for it\n", what.ssid_length, (const char *)what.ssid);
				(void)ios_ask(RQ_SCAN, &directed, NULL, 20);
			}
		}
		if (!found) {
			nw_note("nw: ios: %.*s not heard (radio %s): the join waits\n", what.ssid_length, (const char *)what.ssid,
			    radio_ready() ? "up" : "not up");
			delay_for_interval(20000, NSEC_PER_MSEC);
			continue;
		}
		nw_note("nw: ios: the kernel's join of %.*s, attempt %u (radio %s, %u networks heard)\n", what.ssid_length,
		    (const char *)what.ssid, attempt, radio_ready() ? "up" : "not up", heard_count);
		error = attempt == 1 ? hakios_sta_ask_join_standing(&what) : hakios_sta_ask_join(&what);
		for (unsigned waited = 0; error == 0 && hakios_sta_busy() && waited < 600; waited++) {
			delay_for_interval(100, NSEC_PER_MSEC);
		}
		nw_note("nw: ios: the kernel's join, attempt %u: asked %d, %s\n", attempt, error, joined ? "JOINED" : "not joined");
		if (!joined) {
			delay_for_interval(20000, NSEC_PER_MSEC);
		}
	}
	thread_terminate(current_thread());
}

void hakios_nw_ios_init(void);

static void ios_init_now(void);
/* (2026-12-05) boot-arg nw_ios_late=1: the iOS side only once the radio's firmware is up (the early resets) */
static void
ios_late_thread(__unused void *parameter, __unused wait_result_t result)
{
	unsigned waited = 0;

	while (!radio_ready() && waited < 600) {
		delay_for_interval(1000, NSEC_PER_MSEC);
		waited++;
	}
	nw_note("nw: ios: nw_ios_late: the radio is %s after %u s: en0 and the station now\n", radio_ready() ? "up" : "NOT up", waited);
	ios_init_now();
	thread_terminate(current_thread());
}

void
hakios_nw_ios_init(void)
{
	uint32_t late = 0;

	if (!hakios_nw_ios()) {
		return;
	}
	PE_parse_boot_argn("nw_ios_late", &late, sizeof(late));
	if (late != 0) {
		thread_t thread;

		if (kernel_thread_start(ios_late_thread, NULL, &thread) == KERN_SUCCESS) {
			thread_deallocate(thread);
			nw_note("nw: ios: nw_ios_late=1: en0 and the station wait for the radio\n");
			return;
		}
	}
	ios_init_now();
}

static void
ios_init_now(void)
{
	txq = kalloc_data(NW_IOS_TXQ * sizeof(*txq), Z_WAITOK | Z_ZERO);
	if (txq == NULL) {
		say("ios: no memory for the send queue\n");
		return;
	}
	read_address();
	memcpy(ios_link.address, ios_address, 6);
	memcpy(ios_station.address, ios_address, 6);
	if (!hakios_net_attach(&ios_link)) {
		nw_note("nw: ios: en0 is taken: the radio is not given to iOS\n");
		return;
	}
	hakios_sta_attach(&ios_station);
	nw_note("nw: ios: the radio is en0 and iOS's Wi-Fi station (it scans once its firmware is up)\n");
	{
		char ssid[40] = { 0 };
		thread_t thread;

		if (PE_parse_boot_argn("nw_ssid", ssid, sizeof(ssid)) && ssid[0] != 0 &&
		    kernel_thread_start(ios_join_thread, NULL, &thread) == KERN_SUCCESS) {
			thread_deallocate(thread);
		}
	}
}

/*
 * ---- (12377) the start, and the umbrella boot-arg ------------------------------------------------------------------------
 *
 * nw=1 (2026-11-24): the set 16.5's start-ios.ps1 -WiFi gave, in four characters -- the kernel's command line keeps 607 and
 * cuts the rest silently. Each is still overridden by its own boot-arg (nw=1 nw_bw=0: the set without the BW log).
 */
void hakios_pcie_init(void);            /* board/pcie.c: peach=1 starts the runtime's thread there, peach_wait s later */

static const struct {
	const char *name;
	uint32_t value;
	uint32_t level;          /* (2026-11-28) the least nw=N it belongs to (0: nw=1) */
} nw_umbrella[] = {
	{ "pcie_bten", 2 },             /* BT_EN left as it is: Bluetooth's half is its own driver's */
	{ "pcie_wcal", 1 },             /* the XO calibration asked of the PMIC before the boot ROM */
	{ "peach", 1 },                 /* the radio's thread (board/pcie.c) ... */
	{ "peach_wait", 30 },           /* ... 30 s after the drivers: the system up first */
	{ "nw_skipreset", 1 },          /* no MHI reset right after a cold power cycle */
	{ "nw_cycles", 8 },             /* the runtime's restarts may power-cycle the chip, 8 times (16.5: 25) */
	{ "nw_ios", 1 },                /* en0 and Darwin's Wi-Fi station */
	{ "nw_b", 1 },                  /* the join tests' baseline: nw_imps=0 nw_eapol_eth=1 nw_uncached=1 */
	{ "nw_bw", 1 },                 /* (12377) the MHI bandwidth-scale requests logged */
	{ "nw_rxd", 16 },               /* (wifi-2) the first 16 received buffers' descriptors checked */
	{ "nw_diag_bytes", 48000 },     /* the end of the firmware's own log at a death (its transmit power lines are in it) */
	/* nw=2 (2026-11-28, WI-FI REDO): nw=1's set and the 11-27 lead (MHI BW requests carried out, Android's host cap) and
	 * the start-up record (nw_wmidump=2); with nw_a=MASK the line stays short enough for cell=1 too */
	{ "nw_bw", 4, 2 },
	{ "nw_hostcap", 7, 2 },
	/* (fix 2) nw_wmidump=2 taken out of nw=2: give it on its own */
};

bool
hakios_nw_bootarg(const char *name, void *value, int size)
{
	static int umbrella = -1;
	uint32_t on = 0;

	/* (the kernel's own reader: the name in parentheses is not this file's macro) */
	if ((PE_parse_boot_argn)(name, value, size)) {
		return true;
	}
	if (umbrella < 0) {
		umbrella = (PE_parse_boot_argn)("nw", &on, sizeof(on)) ? (int)on : 0;
	}
	if (umbrella == 0 || size != (int)sizeof(uint32_t)) {
		return false;
	}
	/* (2026-12-06) the Peach core (nw_pk=1) runs without the PMIC XO calibration: asking for it knocked the
	 * modem off the network ~7 s after the first scan, for good (bisected: pk12wcal0 stayed registered,
	 * every wcal=1 boot lost it); the Peach firmware boots and calibrates fine without it. pcie_wcal=1 still asks. */
	if (strcmp(name, "pcie_wcal") == 0) {
		uint32_t pk = 0;

		if ((PE_parse_boot_argn)("nw_pk", &pk, sizeof(pk)) && pk != 0) {
			memset(value, 0, sizeof(uint32_t));
			return true;
		}
	}
	{
		int found = -1;

		for (unsigned k = 0; k < sizeof(nw_umbrella) / sizeof(nw_umbrella[0]); k++) {
			if (strcmp(name, nw_umbrella[k].name) == 0 && (int)nw_umbrella[k].level <= umbrella) {
				found = (int)k;        /* (the last one that fits: nw=2's over nw=1's) */
			}
		}
		if (found >= 0) {
			memcpy(value, &nw_umbrella[found].value, sizeof(uint32_t));
			return true;
		}
	}
	return false;
}

/*
 * board/drivers.c, on a board with "wifi-peach", right after en0's own start (hakios_net_init): nothing unless nw=1 (or
 * peach=1, or pcie=N for the step-by-step test). Then en0 on the radio and Darwin's Wi-Fi station at once (nw_ios=1: iOS's
 * Wi-Fi side looks for its interface only once, early), and the radio's thread, which powers the chip, trains the link
 * and runs the runtime peach_wait s later.
 */
void
hakios_peach_init(void)
{
	uint32_t on = 0, peach_on = 0, steps = 0;

	(void)PE_parse_boot_argn("nw", &on, sizeof(on));
	(void)PE_parse_boot_argn("peach", &peach_on, sizeof(peach_on));
	(void)PE_parse_boot_argn("pcie", &steps, sizeof(steps));
	if (peach_on == 0 && steps == 0) {
		return;
	}
	nw_note("nw: the peach radio on PCIe 0 (nw=%u, peach=%u, pcie=%u); its runtime is %s this kernel\n", on, peach_on, steps,
	    nw_runtime_present() ? "in" : "NOT in");
	nw_note("nw: host cap: nw_hostcap=%u (12g: 1 DDR range, 2 wake MSI 13, 4 platform name), nw_bw=%u, nw_a=%u, nw_wmidump=%u, "
	    "nw_credits=%u, nw_nwifi=%u\n", nw_arg("nw_hostcap", 0), nw_arg("nw_bw", 0), nw_arg("nw_a", 0), nw_arg("nw_wmidump", 1),
	    nw_arg("nw_credits", 0), nw_arg("nw_nwifi", 0));    /* (WI-FI REDO) what this boot's line gives the runtime */
	if (peach_on != 0) {
		extern bool hakios_pk_wanted(void);
		extern void hakios_pk_ios_init(void);

		if (hakios_pk_wanted()) {	/* (2026-12-06) board/pk.c makes en0 and the station */
			hakios_pk_ios_init();
		} else
		hakios_nw_ios_init();   /* nw_ios=1: en0 and the station now, the radio's firmware later */
	}
	hakios_pcie_init();
}
