/*
 * MiniIOMobileFramebuffer: a stand-in for Apple's display driver family, as seen by
 * IOMobileFramebuffer.framework (and through it by CoreAnimation's window server).
 *
 * The display is the framebuffer the boot loader left us (the one the kernel's text console
 * draws on). There is no hardware behind it that we drive: a "swap" copies the pixels of the
 * surfaces of its layers into that memory, and "vsync" is a timer.
 *
 * The protocol (selectors and the layout of the swap request) was worked out from the
 * user-space side of Darwin 16.5. Everything not implemented is logged once.
 */

#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOKitKeys.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSSymbol.h>
#include <libkern/c++/OSCollectionIterator.h>
#include <kern/thread_call.h>
#include <kern/thread.h>
#include <kern/clock.h>
#include <pexpert/pexpert.h>
#include <sys/systm.h>
#include <sys/proc.h>

extern "C" {
#include <console/video_console.h>
extern struct vc_info vinfo;            /* the boot framebuffer, as the text console knows it */
}

#include <IOKit/IOBufferMemoryDescriptor.h>
#include <machine/machine_routines.h>
#include <arm_neon.h>

#include "MiniIOSurface.h"

extern "C" void hakios_tl(const char * format, ...) __printflike(1, 2);
/* (direct display step 1: where a surface's pages are) */
extern "C" ppnum_t pmap_find_phys(pmap_t, addr64_t);   /* (kernel_pmap is declared already) */
/* hakios: once user space owns the console the kernel's IOLog reaches no log we can read: say it in the loader's */
#define IOLog(...) hakios_tl(__VA_ARGS__)


/* IOConnectCallMethod selectors of the framebuffer user client (Darwin 16.5) */
enum {
	kFBMethodGetLayerDefaultSurface = 3,
	kFBMethodSwapBegin              = 4,
	kFBMethodSwapEnd                = 5,
	kFBMethodSwapWait               = 6,
	kFBMethodGetID                  = 7,
	kFBMethodGetDisplaySize         = 8,
	kFBMethodRequestPowerChange     = 12,
	kFBMethodSwapSignal             = 20,
	kFBMethodGetDigitalOutState     = 25,
	kFBMethodGetDotPitch            = 28,
	kFBMethodGetDisplayArea         = 29,
	kFBMethodSwapCancel             = 52,
	kFBMethodGetColorRemapMode      = 57,
	kFBMethodNotifications          = 72,
	kFBMethodChangeFrameInfo        = 73,
	kFBMethodSupportedFrameInfo     = 74,
	kFBMethodGetCurrentAbsoluteTime = 77,
	kFBMethodGetBlock               = 79,
	kFBMethodSwapCancelAll          = 81,
	kFBMethodGetProtectionOptions   = 82,
};

/* The swap request (IOMobileFramebufferSwapEnd): 0x46c bytes, of which we read these. */
#define SWAP_SIZE               0x46c
#define SWAP_ID                 0x50
#define SWAP_SURFACE(layer)     (0x54 + 4 * (layer))    /* surface number, 0 = none */
#define SWAP_SOURCE(layer)      (0x64 + 16 * (layer))   /* x, y, width, height in the surface */
#define SWAP_ENABLED(layer)     (0xa4 + 4 * (layer))
#define SWAP_DEST(layer)        (0xc4 + 16 * (layer))   /* x, y, width, height on the display */
#define SWAP_LAYERS_SET         0x104                   /* bit per layer given in this swap */
#define SWAP_LAYERS_CLEARED     0x108
#define SWAP26_SIZE             0x588                   /* Darwin 26's request ... */
#define SWAP26_SHIFT            0x48                    /* ... with these fields that much further on */
#define SWAP_LAYERS             4

#define kFBNotifyVSync          5
#define kFBNotifyTypes          8
#define kFBRefreshHz            60                      /* matches the 60 Hz hardware scanout left by DisplayDxe; overridable via fb_hz */

#define FRAME_TIMES             64                      /* milliseconds told apart between two frames */
#define FRAME_PAUSE             90                      /* from so many on, nothing was moving: not a slow frame */
#define SWAP_GPU_MS             500                     /* a frame the GPU has not drawn by then is shown as it is */
#define SWAP_NEW_MS             33                      /* ... and one not yet given to the GPU at all is waited for this long (show()) */
#define SHOWN_SLOTS             8                       /* the surfaces whose last shown submission is kept (fShown) */
#define SWAP_HELD_MS            700                     /* a swap that cannot be taken by then is not shown at all */

#define FOURCC(a, b, c, d) ((uint32_t)(a) << 24 | (uint32_t)(b) << 16 | (uint32_t)(c) << 8 | (uint32_t)(d))

static uint64_t gFBLogged[2];           /* selectors already reported */
static uint8_t  gFBCalls[128];          /* how many calls of each selector were traced */

/*
 * The display user space is told about. The system carries the identity of an iPhone (the loader's
 * identity.h, from the IPSW's device tree), and Darwin knows what screen that phone has: with any other
 * size MobileGestalt reports an unknown screen class and the user interface has no layout for it.
 * So the display is always the iPhone's -- the loader puts its pixels in /chosen/display-size and its
 * scale in /chosen/display-scale -- and a swap scales the picture to the panel that is really there
 * (in QEMU the loader makes the panel exactly this size and nothing is scaled). Without the loader's
 * word it is the iPhone X's. Boot-args fbwidth= and fbheight= change the size reported (0: the panel's).
 */
#define kFBDefaultWidth         1125
#define kFBDefaultHeight        2436
#define kFBDotsPerInch          458             /* the iPhone X's: other widths are given in proportion */
#define kFBNotGiven             0xffffffffu

static TUNABLE(uint32_t, gFBWidth, "fbwidth", kFBNotGiven);
static TUNABLE(uint32_t, gFBHeight, "fbheight", kFBNotGiven);
/*
 * Boot-arg fbscale=N: the same points drawn at N pixels a point instead of the iPhone's own scale (fbscale=2 on
 * an iPhone X's 375 x 812 points). Everything that is drawn is drawn by the processor, and this is that many
 * fewer pixels to draw; the picture is then enlarged to the panel and is that much less sharp.
 */
#define kFBDefaultScale         3
static TUNABLE(uint32_t, gFBScale, "fbscale", 0);
/* Boot-arg fbtrace=N: log the first N calls of every selector (default 3). */
static TUNABLE(uint32_t, gFBTrace, "fbtrace", 3);

/*
 * A recording of the screen, for a machine one cannot look at while it runs (the phone is
 * reached only through the boot loader, before and after the kernel).
 * Boot-args rec_secs=N [rec_start=S] [rec_mb=M]: from S seconds after the first frame, for N
 * seconds, every frame that is shown is also kept -- one pixel of every REC_STEP in each
 * direction, three bytes a pixel -- in a piece of memory of M megabytes (default 480, which
 * is 520 frames) that is left in place when the kernel returns to the loader. The loader
 * hands it to the host ("bench recording"), where tools/recording.py makes a video of it.
 *
 *   struct rec_header, then per frame: struct rec_frame, width * height pixels (R, G, B)
 *
 * Boot-arg rec_ring=1: when the memory is full the recording does not stop but goes on over its
 * oldest frames, so that what it holds at the end is the last of the run: for something that
 * happens once in a long session, the run is ended right after it (five fingers) and the frames
 * before it are there. The header ("RWREC003") says where the oldest frame is (frames are all
 * the same size, one after the other) and when the recording began, in the kernel's time, for the
 * frames to be matched with what the window server's per-frame lines (glframes=1,
 * userland/src/eagl.c) say. rec_step=N (2 to 8, default 3) keeps one pixel of every N instead of 3:
 * N = 4 holds 1.8 times as many frames, 6 four times. The memory is taken from the system's for the
 * whole run: 640 MB of it under a long session of applications had Darwin killing processes for
 * memory, SpringBoard and the window server among them (two respring in one run); 256 did not.
 */
static TUNABLE(uint32_t, gRecSeconds, "rec_secs", 0);
static TUNABLE(uint32_t, gRecStart, "rec_start", 0);
static TUNABLE(uint32_t, gRecMegabytes, "rec_mb", 480);
static TUNABLE(uint32_t, gRecRing, "rec_ring", 0);
static TUNABLE(uint32_t, gRecStep, "rec_step", 3);
static TUNABLE(uint32_t, gDiff, "fb_diff", 0);
/*
 * Boot-arg fb_filter=0: the picture is scaled to the panel nearest neighbour, as it once was. The
 * iPhone's 1125 x 2436 on this panel's 1080 x 2400 is 45 columns and 36 rows fewer: nearest
 * neighbour leaves out every 25th column and every 67th row, and where one of them goes through a
 * letter or a slanting line, that is a step in it or a stroke a pixel thinner -- text and lines a
 * little crooked, here and there and never in the same places twice. By default every pixel of the
 * panel is worked out from the four of the picture around where it falls (bilinear).
 */
static TUNABLE(uint32_t, gFilter, "fb_filter", 1);
/*
 * (popsicle 2026-12-07) The panel itself already refreshes at 120 Hz (INTF_1 counted 122 frames a second before any command:
 * kernel.hz120b-1207); iOS is told kFBRefreshHz. fb_hz=120 tells it 120 (board/backlight.c also sends the panel its 120 Hz
 * set): up to 104 frames a second, unevenly, while every frame is copied by the CPU -- 60 stays the default until it is not.
 */
static TUNABLE(uint32_t, gRefreshHz, "fb_hz", 120);     /* (default 120 since kernel.dd4-120-1207 with fb_direct, owner OK'd 12-07; fb_hz=60 = as before) */
static TUNABLE(uint32_t, gOnTheBeat, "fb_beat", 0);
/*
 * Boot-arg fb_double=1: the frame is scaled into a copy in ordinary memory first and copied to the
 * panel's memory afterwards. Without a tearing-effect signal or a page flip that hides no tear, and on
 * the phone (30 October, rc.jobs.latency-bench, tools/smoothness.py) it cost the window server: the
 * presenter took 5.4 ms a frame instead of 3.1 (median) and twice as many of the window server's own
 * frames took over 16.7 ms, the copy's memory traffic beside the GPU's. Off by default.
 */
static TUNABLE(uint32_t, gDoubleBuffer, "fb_double", 0);
/*
 * Boot-arg fb_threads=N (1 to 8): so many processors scale a frame onto the panel together (see
 * drawRows()). Three by default: a frame is in the panel's memory 3 ms after its turn instead of 9
 * to 10 (the phone, 15 October; fb_threads=1 is how it was).
 */
static TUNABLE(uint32_t, gThreads, "fb_threads", 4);
/* Boot-arg fb_direct=1 (popsicle, 2026-12-07): the display reads whole-display frames itself, no copy (see show()). */
static TUNABLE(uint32_t, gDirect, "fb_direct", 1);      /* (default since kernel.dd2-1207, owner OK'd 12-07) */
extern "C" bool hakios_dd_show(const void * pixels, uint32_t width, uint32_t height, uint32_t stride);
extern "C" void hakios_dd_off(void);
/*
 * Boot-arg fb_neon=0: a pixel at a time, as before (popsicle, 2026-11-25). fb_one=0: with fb_double=1, the copy to the panel's
 * memory after the whole frame is drawn, as before; by default, when one layer covers the panel and no readout is waited
 * for, each stripe is copied right after it is drawn, out of the cache of the core that drew it.
 */
static TUNABLE(uint32_t, gNeon, "fb_neon", 1);
static TUNABLE(uint32_t, gOnePass, "fb_one", 1);
/*
 * Boot-arg fb_same=0: every frame scaled whole, as before. By default (popsicle, 2026-11-25, r4-perf), a frame of one layer that
 * covers the panel (fb_one's case) is first compared with a copy of the picture last drawn, SAME_ROWS rows at a time, by all the
 * drawers (what differs is copied over); a stripe of the panel whose rows of the picture are all as they were is then neither
 * scaled nor copied to the panel: the panel's memory has it already. The window server drew 60 frames a second on a still
 * screen (boot-b10b-1721.log: 301 frames in 5 s, its GPU submissions up 120 a second) and scaling them, 2.3 ms on four cores
 * a frame, was nearly all of kernel_task's 17 s of CPU in 30 s (cputop). After a frame of which nearly every block changed
 * (a scroll), the next SAME_REST are drawn whole without comparing: the comparison is paid once in SAME_REST + 1 frames then.
 */
static TUNABLE(uint32_t, gSame, "fb_same", 1);
#define SAME_ROWS               8                       /* rows of the picture compared as one block */
#define SAME_REST               7
/*
 * Boot-arg fb_yuv=1: a swap layer of two planes ('420f', '420v': a video's frames, the camera's preview) is drawn as
 * well, under the others, and the four-byte layers drawn after it in that swap are laid over it by their alpha
 * (premultiplied, as CoreAnimation renders them). iOS hands a video to the display as a layer of its own and leaves a
 * transparent hole for it in the layer of everything else; without, the hole is a black one (Camera.app's preview).
 * On by default (fb_yuv=0: such a layer is left out, as before); a swap without one is drawn as before either way.
 */
static TUNABLE(uint32_t, gYUV, "fb_yuv", 1);
/*
 * (12-07 ml2/ml3) "IOMFBNumLayers" { MaxNumLayers } for CoreAnimation; 0 = not published (DEFAULT). TRAP: MaxNumLayers=1 (ml3)
 * makes backboardd send ONE swap and then nothing (no UI, the boot dies back to the loader, twice); a plain number (ml2) is ignored.
 */
static TUNABLE(uint32_t, gLayers, "fb_layers", 0);
/*
 * (popsicle, 2026-11-25) A swap names the layers it gives (SWAP_LAYERS_SET) and, of those, the ones it takes away
 * (SWAP_LAYERS_CLEARED): IOMobileFramebufferSwapSetLayer sets a layer's bit in both without a surface, in the first alone with
 * one, and SwapBegin starts with neither. A layer in neither stays on the display as it was. QuartzCore uses that: with
 * Camera's preview open, every swap without a new video frame gave layer 1 only ("surfaces 0 267 0 0 ... 104:2", between
 * "surfaces 0 267 284 0 ... 104:7 108:1"), and was drawn here as if the video were gone -- the preview off and on again at
 * each of its frames, 3.5 times a second. By default such a layer is drawn again from its last swap (fb_keep=0: as before).
 */
static TUNABLE(uint32_t, gKeepLayers, "fb_keep", 1);
/*
 * (popsicle, 2026-11-29) A four-byte layer drawn after another one in the same swap is laid over it by its alpha
 * (premultiplied), as over a video (fb_yuv). iOS hands an application's full-screen CAMetalLayer to the display as a layer
 * of its own (Subway Surfers' drawables, surfaces 410-412, came as layer 0 of the swaps) and draws everything else -- the
 * home indicator, Maps' buttons -- in a second layer with a transparent hole over it. Copied as it was, that hole wrote
 * black over the game: Subway black while focused (its app-switcher snapshot fine), Maps black under its UI.
 * Boot-arg fb_over=0: every four-byte layer copied over what is there, as before.
 */
static TUNABLE(uint32_t, gOverLayers, "fb_over", 1);
/*
 * Boot-arg fb_small=0: the drawers anywhere, as before. By default, on a phone with slower cores
 * (three Cortex-A55 beside four A78 on a Snapdragon 780G), the presenter and its helpers are bound to those, one
 * each, and there are no more of them than there are such cores. Kernel threads run above every
 * thread of the user interface: drawing a frame on four of the fast cores at once took them from
 * SpringBoard, the window server and the application for 5 to 9 ms of every frame, and during a
 * launch interrupted by the home gesture all seven cores were busy (the phone, 30 October). The
 * scaling streams through memory and keeps up on the small cores.
 */
static TUNABLE(uint32_t, gSmallCores, "fb_small", 1);
extern "C" unsigned hakios_slow_cores(void);           /* osfmk/arm64/psci_smp.c */
extern "C" int hakios_bind_slow_core(unsigned n);

static void
bindDrawer(unsigned index, const char * who)
{
	int cpu;

	if (!gSmallCores || hakios_slow_cores() < 2) {
		return;
	}
	cpu = hakios_bind_slow_core(index);
	if (cpu >= 0) {
		IOLog("MiniIOMobileFramebuffer: %s on cpu %d, a slower core\n", who, cpu);
	} else {
		IOLog("MiniIOMobileFramebuffer: %s anywhere: no slower core up for it\n", who);
	}
}
#define SWAP_QUEUE              2                       /* frames that may wait for the panel at most (fb_queue) */
static TUNABLE(uint32_t, gQueue, "fb_queue", 2);
static inline unsigned
swapQueue(void)
{
	/*
	 * (dd4, fb_direct) One frame waiting at most: the window server takes turns with three surfaces, and with two swaps
	 * waiting it drew into the one the display still read while the presenter waited for the next refresh to take the frame
	 * after it -- a second of flicker at every animation (dd3, opening apps, the lock screen). Copied, that surface had been
	 * read long before. With one waiting, the surface it draws into next was replaced on the panel before its swap was given.
	 */
	if (gDirect) {
		return 1;
	}
	return gQueue >= 1 && gQueue <= SWAP_QUEUE ? gQueue : 1;
}
/*
 * Boot-arg touch_lat=1: a line for every swap handed over ("tl: s ID at US") and for every frame
 * put on the panel ("tl: v ID ready US shown US done US": the GPU done with it, its beat come, the
 * pixels in the panel's memory), in microseconds of mach_absolute_time, for measuring how long a
 * touch takes to show (tools/latency.py; the touch's own lines: bsd/dev/board/input.c).
 */
static TUNABLE(uint32_t, gTouchLat, "touch_lat", 0);

static inline uint64_t
micros(uint64_t absolute)
{
	uint64_t ns;

	absolutetime_to_nanoseconds(absolute, &ns);
	return ns / 1000;
}

static inline uint32_t
refreshHz(void)
{
	return gRefreshHz >= 1 && gRefreshHz <= 240 ? gRefreshHz : kFBRefreshHz;
}
static inline uint32_t
recStep(void)
{
	return gRecStep >= 2 && gRecStep <= 8 ? gRecStep : 3;
}
#define REC_STEP        recStep()

/*
 * The panel's own refresh (boot-arg fb_scan, on by default; bsd/dev/board/adreno.c says where it is
 * read from). A command-mode panel: at each of its refreshes the display controller
 * reads this framebuffer out to it, top to bottom, in about half a refresh, and leaves it alone the
 * rest. Redwood's is a video one, read out all the time but its blanking (8.23 of 8.34 ms): a band then
 * has a refresh's time between its two readouts, the next band a line later. Without this its frames
 * were written whenever they came, and with frames coming faster than 60 a second the panel showed
 * bands of the frame before. Two things follow from knowing when:
 *   - the refresh told to the window server (the "vsync" of the user client below) is the panel's,
 *     not a timer of ours that drifts against it: a frame now and then shown twice and the next not
 *     at all is what such a drift looks like;
 *   - every band of rows of a frame is written only between the readout of it before (already
 *     read, the band may change) and the next (it must be done by then), all bands for the same
 *     next readout, the frame's target: that readout shows all of the new frame, none of it torn.
 * The model: a readout began at `start` (the counter said `frame`), they come every `period`, and a
 * line takes `line_ticks` to read out. It is kept up to date from the counters (scanObserve()).
 */
extern "C" bool hakios_display_scan_start(void);
extern "C" bool hakios_display_scan(uint32_t * frame, uint32_t * line);
extern "C" bool hakios_display_scan_video(void);
static TUNABLE(uint32_t, gScan, "fb_scan", 1);
/* fb_scan_lead=US: the first lead from a frame's start to its target, 1000 to 8000 microseconds (default 2000) */
static TUNABLE(uint32_t, gScanLeadUs, "fb_scan_lead", 2000);

struct panel_scan {
	bool            ok;
	uint32_t        lines;          /* lines a readout */
	uint64_t        line_ticks;     /* absolute time a line */
	uint64_t        period;         /* absolute time from one readout to the next */
	uint64_t        start;          /* when the latest readout seen began */
	uint32_t        frame;          /* ... and the frame counter during it */
	uint64_t        ref_start;      /* the first readout seen, for the period */
	uint32_t        ref_frame;
};
static struct panel_scan gPanel;
#define SCAN_MARGIN_US  250             /* kept between a band's writing and the readout of it */

static inline uint64_t
usToAbs(uint64_t us)
{
	uint64_t t;

	nanoseconds_to_absolutetime(us * NSEC_PER_USEC, &t);
	return t;
}

/* Read the counters once; while a readout is going on, it says exactly when it began. */
static void
scanObserve(void)
{
	uint32_t frame, line;
	uint64_t now;

	if (!gPanel.ok || !hakios_display_scan(&frame, &line)) {
		gPanel.ok = false;
		return;
	}
	now = mach_absolute_time();
	if (line < 8 || line > gPanel.lines) {
		return;                         /* between two readouts (the counter stands at 1) */
	}
	gPanel.start = now - (uint64_t) line * gPanel.line_ticks;
	gPanel.frame = frame;
	if (frame - gPanel.ref_frame >= 240) {   /* four seconds and more: the period, to a part in 10^5 */
		gPanel.period = (gPanel.start - gPanel.ref_start) / (frame - gPanel.ref_frame);
	}
}

/* The first readout to begin at `after` or later. */
static uint64_t
scanNextStart(uint64_t after)
{
	uint64_t start = gPanel.start, period = gPanel.period;

	if (after <= start) {
		return start;
	}
	return start + (after - start + period - 1) / period * period;
}

/*
 * Before rows [y0, y1) are written for the readout that begins at `target`: wait until the readout
 * before it has read them. Says false if it is too late for them to be in time (the readout of
 * them in `target` begun or about to): written then, the frame is torn there.
 */
static bool
scanWaitRows(int32_t y0, int32_t y1, uint64_t target)
{
	uint64_t open, now = mach_absolute_time(), margin = usToAbs(SCAN_MARGIN_US);

	if (target == 0 || y1 <= y0) {
		return true;
	}
	open = target - gPanel.period + (uint64_t) y1 * gPanel.line_ticks + margin;
	if (now < open && open - now < gPanel.period) {
		clock_delay_until(open);
		now = mach_absolute_time();
	}
	return now + margin < target + (uint64_t) y0 * gPanel.line_ticks;
}

/* ... and after: were they written in time? */
static inline bool
scanInTime(int32_t y0, uint64_t target)
{
	return target == 0 || mach_absolute_time() <= target + (uint64_t) y0 * gPanel.line_ticks;
}

struct rec_header {
	char     magic[8];              /* "RWREC003" */
	uint32_t width, height;
	uint32_t frames;
	uint32_t oldest;                /* the place of the oldest frame (rec_ring; 0 until the memory has once been full) */
	uint64_t began;                 /* when the first frame was recorded, in nanoseconds of the kernel's time */
};
struct rec_frame {
	uint64_t nanoseconds;           /* since the first frame of the recording */
};

extern "C" uint64_t loader_recording[3];        /* { physical address, bytes, kernel address }: osfmk/arm64/loader_return.c */

/*
 * The panel's light made in software (bsd/dev/board/backlight.c, backend soft: a machine whose panel's
 * light cannot be set, QEMU among them): the frame is drawn into a copy in memory (as with fb_double)
 * and darkened on its way to the panel, so that a new level can be shown at once from that copy, also
 * when no new frame comes.
 */
extern "C" bool hakios_backlight_soft(void);
extern "C" uint32_t hakios_backlight_dim(void);
extern "C" void hakios_backlight_set_redraw(void (*redraw)(void));

static inline uint32_t
dimPixel(uint32_t pixel, uint32_t dim)
{
	uint32_t rb = ((pixel & 0x00ff00ffu) * dim >> 8) & 0x00ff00ffu;
	uint32_t ga = (((pixel >> 8) & 0x00ff00ffu) * dim) & 0xff00ff00u;

	return rb | ga;
}

/* Rows from the copy in memory to the panel: as they are, or darkened (aligned 32-bit stores only). */
static void
toPanel(uint8_t * to, const uint8_t * from, size_t bytes)
{
	uint32_t dim = hakios_backlight_dim();

	if (dim >= 256) {
		memcpy(to, from, bytes);
		return;
	}
	volatile uint32_t * out = (volatile uint32_t *) to;
	const uint32_t * in = (const uint32_t *) from;

	for (size_t i = 0, n = bytes / 4; i < n; i++) {
		out[i] = dimPixel(in[i], dim);
	}
}

static uint32_t
swapWord(const uint8_t * swap, unsigned offset)
{
	uint32_t value;

	memcpy(&value, swap + offset, sizeof(value));
	return value;
}

/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * */

struct RowJob;

/* Four pixels of a panel row: where in the eight of the picture's row from `first` on they and their right neighbours are. */
struct ColumnGroup {
	uint8_t  left[16], right[16], weight[16];
	uint32_t first;
};

class IOMobileFramebuffer : public IOService
{
	OSDeclareDefaultStructors(IOMobileFramebuffer);

public:
	IOLock *        fLock;
	uint8_t *       fBase;                  /* the boot framebuffer: the panel */
	uint8_t *       fBackBuffer;            /* RAM backbuffer for tear-free double buffering */
	IOBufferMemoryDescriptor * fBackBufferDescriptor;
	uint32_t        fPanelWidth, fPanelHeight, fRowBytes;
	uint32_t        fWidth, fHeight;        /* the display as user space sees it */
	MiniIOSurface * fDefaultSurface;
	uint32_t        fSwapID;
	uint32_t        fSwapsShown;
	uint32_t        fLayersShown;           /* which layers the last swap had a surface in */
	bool            fGraphics;              /* the text console has been told to stop */
	/*
	 * A frame goes to the panel when the GPU is done with it: a thread of ours waits for that
	 * and copies it there, and whoever made the frame is back at the next one meanwhile. One
	 * frame waits at a time: the swap after it is held, in SwapEnd, until this one is being
	 * copied to the panel. Whoever draws is so at most two frames ahead of the panel, and
	 * needs a third surface to be that: CoreAnimation makes itself a new one for every frame.
	 * By default two frames may wait (boot-arg fb_queue=1: one, as before): CoreAnimation draws on a
	 * clock of its own, and a SwapEnd held past its next tick makes that tick late, the clock going
	 * on from there (rc.jobs.fps: 28% of the frames over 16.7 ms with two, 33% with one).
	 */
	IOLock *        fSwapLock;              /* around the next five */
	uint8_t         fSwap[SWAP_QUEUE][SWAP_SIZE];   /* the swaps on their way to the panel (fb_queue), from fSwapFirst on */
	MiniIOSurface * fSwapSurfaces[SWAP_QUEUE][SWAP_LAYERS]; /* ... their surfaces, held from SwapEnd on: their maker may let go of them */
	unsigned        fSwapFirst, fSwapsWaiting;
	struct {
		MiniIOSurface * surface;                /* held; NULL: the layer is empty */
		uint32_t        sid, enabled;
		uint8_t         source[16], dest[16];
	}               fKept[SWAP_LAYERS];             /* each layer as the last swap that gave it left it (fb_keep; under fSwapLock) */
	int             fKeptPid;                       /* ... and whose swap that was: another window server starts without any */
	uint32_t        fStatVideo, fStatVideoKept;     /* frames with a video layer, and those of them whose swap did not give it */
	uint32_t        fStatLaid;                      /* fb_over: frames with a four-byte layer laid over another */
	/*
	 * ... and not whenever the GPU happens to be done, but on a beat of the refresh rate
	 * (boot-arg fb_beat=0: at once): frames then follow each other at an even pace whatever
	 * each took to draw, as long as there is one for every beat. The beat is this driver's own.
	 * (CoreAnimation does not go by the refresh notifications of this driver -- it never asks
	 * for them -- but by a clock of its own at the rate it reads here; and where the panel's
	 * scan is nobody can read: the display block's register clock is off.) It starts with a
	 * frame that comes later than a beat and a half after the one before -- the first after a
	 * pause, or every one of a renderer that does not keep up, the software one: such a frame
	 * is shown at once, a beat would only make it later still -- and gives way by an eighth of
	 * what a frame is early or late, so that frames are ready some six milliseconds before
	 * their beat: neither a slow one nor a quick one then lands on the wrong side of it.
	 */
	uint64_t        fBeat;                  /* the beat the last frame was shown on */
	uint64_t        fReady;                 /* when the last frame was ready to be shown */
	uint32_t        fStatOnBeat;            /* frames that waited for a refresh, and for how long together */
	uint64_t        fStatBeatWait;
	uint32_t        fStatSurfaces[8];       /* the first different surfaces the bottom layer was given */
	uint32_t        fStatHeld, fStatLost;   /* swaps that waited for the one before; that gave up waiting */
	uint64_t        fSwapTime;              /* when the last swap was handed over */
	uint32_t        fStatSwapsLate;         /* swaps that came more than a refresh and a quarter after the one before (and no pause) */
	uint64_t        fStatWaiting;           /* how long frames waited for the GPU here */
	struct {
		uint32_t sid, drawn;
	}               fShown[SHOWN_SLOTS];    /* show(): the GPU submission each surface was last shown after */
	unsigned        fShownNext;
	uint32_t        fStatStale, fStatStaleShown; /* swaps of a surface not drawn again since shown; still not after SWAP_NEW_MS */
	/* how the display is doing: frames and time spent drawing them here since fStatSince */
	uint32_t        fStatFrames;
	uint64_t        fStatSince, fStatDrawing;
	/* ... and how evenly: the time from each frame to the next, counted by the millisecond (the last count: longer) */
	uint64_t        fLastFrame;
	uint32_t        fFrameTimes[FRAME_TIMES + 1], fFramePauses, fFrameLongest;
	/* boot-arg fb_diff=1: which pixels of the panel each frame changed (it costs: the panel's memory is slow to read) */
	bool            fDiff;
	uint64_t        fDiffPixels;
	uint32_t        fDiffLeft, fDiffTop, fDiffRight, fDiffBottom;
	/* the screen recording, if one was asked for */
	bool            fOver;                  /* fb_yuv: the layer drawn now goes over what is there, by its alpha */
	uint32_t *      fColumn;                /* drawLayer(): source column for every panel column */
	uint16_t *      fColumnWeight;          /* ... with fb_filter: how much of the column after it, of 256 */
	struct ColumnGroup * fGroups;           /* ... and both for four columns at a time (blend4()); NULL: one at a time */
	struct ColumnGroup * fGroupRoom;        /* room for a panel row of them */
	bool            fOnlyLayer;             /* show(): the swap has one layer and no video under it */
	bool            fCopied;                /* the frame is in the panel's memory already (fb_one) */
	/* fb_same: the picture last drawn (sw x sh pixels from sx, sy of its surface), its blocks this frame changed, how it was drawn */
	uint32_t *      fSame;
	size_t          fSamePixels;            /* room in fSame */
	uint8_t *       fSameDirty;
	uint32_t        fSameBlocks;            /* room in fSameDirty */
	bool            fSameValid;             /* the panel's memory and fBackBuffer are fSame drawn as fSameKey says */
	bool            fSameUsed;              /* (show()) this frame was drawn that way */
	MiniIOSurface * fDirect;                /* fb_direct: the surface the display reads now (held, shownReading) */
	uint32_t        fStatDirect;            /* fb_direct: frames shown that way, since the last statistics */
	int32_t         fSameKey[11];
	uint32_t        fSameRest;              /* frames still drawn whole after one that changed nearly every block */
	uint32_t        fStatSameFrames, fStatSameWhole, fStatSameStripes, fStatSameSkipped, fStatSameLow, fStatSameHigh;
	uint64_t        fStatCopying;           /* copyBackBuffer(), since fStatSince */
	int32_t         fYUVTable[4][256];      /* drawYUV(): what Cr adds to red, Cb and Cr take from green, Cb adds to blue */
	int32_t         fYUVLuma[256];
	uint32_t *      fBlendRow;              /* ... and a row of the picture blended from two (fBlendRowSize pixels) */
	uint32_t        fBlendRowSize;
	uint8_t *       fRecBase;
	IOBufferMemoryDescriptor * fRecMemory;  /* (whose bytes those are: kept for as long as the kernel runs, the loader reads them after) */
	uint64_t        fRecSize, fRecUsed;
	uint64_t        fFirstFrame, fRecFirst; /* when the first frame was shown, and the first recorded */
	bool            fRecDone;
	bool            fRecWrapped;            /* (rec_ring) the memory has been full once: frames go over the oldest */

	virtual bool start(IOService * provider) APPLE_KEXT_OVERRIDE;
	void publishModes(void);
	MiniIOSurface * defaultSurface(void);
	void present(const uint8_t * swap);
	void show(const uint8_t * swap, MiniIOSurface ** surfaces);
	void presenter(void);
	static void presenterMain(void * self, wait_result_t result);
	void reportFrameTimes(void);
	void drawLayer(MiniIOSurface * s, const int32_t * src, const int32_t * dst);
	bool drawYUV(MiniIOSurface * s, const int32_t * src, const int32_t * dst);
	void drawRows(const struct RowJob * job, int32_t y0, int32_t y1, uint32_t * blendRow);
	void drawShare(const struct RowJob * job, unsigned share, uint32_t * blendRow);
	void compareBlock(const struct RowJob * job, uint32_t block);
	bool stripeChanged(const struct RowJob * job, int32_t y0, int32_t y1);
	bool sameRoom(size_t pixels, uint32_t blocks);
	void drawYUVRows(const struct RowJob * job, int32_t y0, int32_t y1);
	void runJob(struct RowJob * job);
	static void helperMain(void * self, wait_result_t result);
	void copyBackBuffer(void);
	void redrawForLight(void);
	static void lightChanged(void);
	static void lightCall(thread_call_param_t self, thread_call_param_t unused);
	thread_call_t   fLightCall;             /* (backend soft) the copy shown again at a new light */
	/* the scaling shared out (fb_threads): fThreads drawers, the presenter and fThreads - 1 helpers */
	unsigned        fThreads;
	IOLock *        fHelperLock;
	const struct RowJob * fHelperJob;
	uint64_t        fHelperGeneration;
	unsigned        fHelpersBusy, fHelpersStarted;
	uint32_t *      fHelperBlend[7];
	/* the panel's readout this frame is written for (0: no model, write at once), and how far ahead */
	uint64_t        fScanTarget, fScanLastTarget;
	uint64_t        fScanLead;
	volatile uint32_t fScanLate;            /* bands of the frame written too late for their readout */
	uint32_t        fScanCleanFrames, fStatScanLate, fStatScanFrames;
	void scanCalibrate(void);
	void record(MiniIOSurface * s);
};

OSDefineMetaClassAndStructors(IOMobileFramebuffer, IOService);

static IOMobileFramebuffer * gLightFramebuffer;      /* (backend soft) whom a new light is shown by */

static void
setNumber(OSDictionary * dict, const char * key, uint64_t value)
{
	OSNumber * n = OSNumber::withNumber(value, 32);

	if (n != NULL) {
		dict->setObject(key, n);
		n->release();
	}
}

/*
 * The modes of the display, the way CoreAnimation reads them (the properties TimingElements
 * and ColorElements; without a mode it draws nothing). One timing, the panel's size at
 * 60 Hz (boot-arg fb_hz=N: at N), with one colour mode, 8-bit RGB. The identifiers are what "the current mode"
 * (block 0x40) answers with.
 */
#define kFBTimingID     1
#define kFBColorID      1

void
IOMobileFramebuffer::publishModes(void)
{
	/*
	 * Darwin 26 takes the modes the way a real phone's display driver lays them out (an M1's AppleCLCD2,
	 * read with ioreg, is the model here): besides the attributes, each element carries its binary
	 * description (ElementData), and the timing says it is the preferred one. With only the attributes
	 * Darwin 16.5 was content; Darwin 26 found no preferred mode ("preferred mode (0 x 0)", current mode
	 * 16383 x 16383) and never drew. The porches are made up, the pixel clock follows from them.
	 */
	const uint32_t hz = refreshHz();
	const uint32_t hSync = 32, hBack = 42, hFront = 8, vSync = 8, vBack = 42, vFront = 32;
	const uint32_t hTotal = fWidth + hSync + hBack + hFront, vTotal = fHeight + vSync + vBack + vFront;
	const uint64_t pixelClock = (uint64_t) hTotal * vTotal * hz;
	const uint32_t lineRate = (uint32_t) (((pixelClock << 16) / hTotal) / 1000);     /* kHz, 16.16 */
	const uint32_t frameRate = hz << 16;                                            /* Hz, 16.16 */
	uint32_t timingData[20] = {
		0, hTotal, fWidth, hSync, hBack, hFront, lineRate, 1, 0,
		vTotal, fHeight, vSync, vBack, vFront, frameRate, 1, 0,
		(uint32_t) pixelClock, 13, 0,
	};
	uint8_t colorData[32] = { 8 };
	OSDictionary * timing = OSDictionary::withCapacity(24);
	OSDictionary * horizontal = OSDictionary::withCapacity(9);
	OSDictionary * vertical = OSDictionary::withCapacity(9);
	OSDictionary * color = OSDictionary::withCapacity(12);
	OSDictionary * refresh = OSDictionary::withCapacity(6);
	OSDictionary * attributes = OSDictionary::withCapacity(1);
	OSDictionary * product = OSDictionary::withCapacity(1);
	OSArray * timings = OSArray::withCapacity(1);
	OSArray * colors = OSArray::withCapacity(1);
	OSArray * none = OSArray::withCapacity(1);
	OSData * data;
	uint64_t frameTicks;

	if (timing == NULL || horizontal == NULL || vertical == NULL || color == NULL || refresh == NULL ||
	    attributes == NULL || product == NULL || timings == NULL || colors == NULL || none == NULL) {
		goto out;                       /* (what was made is let go again) */
	}
	colorData[12] = 16;                                     /* colorimetry */
	setNumber(color, "ID", kFBColorID);
	setNumber(color, "ElementType", 1);
	setNumber(color, "StandardType", 0);
	setNumber(color, "PixelEncoding", 0);                   /* RGB 4:4:4 */
	setNumber(color, "Depth", 8);
	setNumber(color, "Colorimetry", 16);
	setNumber(color, "EOTF", 0);
	setNumber(color, "DynamicRange", 0);
	setNumber(color, "SupportsDSC", 0);
	setNumber(color, "Score", 240999);
	color->setObject("IsVirtual", kOSBooleanFalse);
	if ((data = OSData::withBytes(colorData, sizeof(colorData))) != NULL) {
		color->setObject("ElementData", data);
		data->release();
	}
	colors->setObject(color);

	setNumber(horizontal, "Active", fWidth);
	setNumber(horizontal, "Total", hTotal);
	setNumber(horizontal, "SyncWidth", hSync);
	setNumber(horizontal, "BackPorch", hBack);
	setNumber(horizontal, "FrontPorch", hFront);
	setNumber(horizontal, "SyncPolarity", 1);
	setNumber(horizontal, "PixelRepetition", 0);
	setNumber(horizontal, "SyncRate", lineRate);
	setNumber(horizontal, "PreciseSyncRate", lineRate);
	setNumber(vertical, "Active", fHeight);
	setNumber(vertical, "Total", vTotal);
	setNumber(vertical, "SyncWidth", vSync);
	setNumber(vertical, "BackPorch", vBack);
	setNumber(vertical, "FrontPorch", vFront);
	setNumber(vertical, "SyncPolarity", 1);
	setNumber(vertical, "PixelRepetition", 0);
	setNumber(vertical, "SyncRate", frameRate);
	setNumber(vertical, "PreciseSyncRate", frameRate);
	setNumber(timing, "ID", kFBTimingID);
	setNumber(timing, "ElementType", 0);
	setNumber(timing, "StandardType", 0);
	setNumber(timing, "TimingType", 3);
	setNumber(timing, "ScanInformation", 0);
	setNumber(timing, "Score", 16346);
	setNumber(timing, "AspectRatio", 13);
	setNumber(timing, "PreciseAspectRatio", (uint64_t) fWidth * 65536 / fHeight);
	setNumber(timing, "ValidPixelEncodings", 1);
	setNumber(timing, "MinimumVariableRefreshRate", 0);
	setNumber(timing, "MaximumVariableRefreshRate", 0);
	timing->setObject("IsPreferred", kOSBooleanTrue);
	timing->setObject("IsVirtual", kOSBooleanFalse);
	timing->setObject("IsOverscanned", kOSBooleanFalse);
	timing->setObject("IsInterlaced", kOSBooleanFalse);
	timing->setObject("IsSplit", kOSBooleanFalse);
	timing->setObject("IsPromoted", kOSBooleanFalse);
	timing->setObject("HorizontalAttributes", horizontal);
	timing->setObject("VerticalAttributes", vertical);
	timing->setObject("ColorModes", colors);
	timing->setObject("DiscreteMediaRefreshRates", none);
	timing->setObject("UnsafeColorElementIDs", none);
	timing->setObject("DSCRequiredColorElementIDs", none);
	if ((data = OSData::withBytes(timingData, sizeof(timingData))) != NULL) {
		timing->setObject("ElementData", data);
		data->release();
	}
	timings->setObject(timing);

	setProperty("TimingElements", timings);
	setProperty("ColorElements", colors);
	setProperty("DPTimingModeId", kFBTimingID, 32);
	setProperty("DisplayWidth", fWidth, 32);
	setProperty("DisplayHeight", fHeight, 32);
	setProperty("PixelClock", pixelClock, 64);
	attributes->setObject("ProductAttributes", product);
	setProperty("DisplayAttributes", attributes);
	nanoseconds_to_absolutetime(NSEC_PER_SEC / hz, &frameTicks);
	setNumber(refresh, "displayMinRefreshInterval", (1ULL << 32) / hz);
	setNumber(refresh, "displayMaxRefreshInterval", (1ULL << 32) / hz);
	setNumber(refresh, "displayMinRefreshIntervalMachTime", frameTicks);
	setNumber(refresh, "displayMaxRefreshIntervalMachTime", frameTicks);
	setNumber(refresh, "displayRefreshStep", 0);
	setNumber(refresh, "displayRefreshStepMachTime", 0);
	setProperty("IOMFBDisplayRefresh", refresh);
	/*
	 * (popsicle, 2026-12-07, ml2) fb_layers=N: tell CoreAnimation the display has N hardware layers ("IOMFBNumLayers", read with
	 * the other limits by QuartzCore's windowserver-apple-display.cpp). With 1 it detaches nothing: a video, the camera's preview,
	 * a game's full-screen CAMetalLayer are blended into the one frame by the GPU, and that frame the display reads itself
	 * (fb_direct). Without it (ml1 log) each came as a YUV or BGRA layer of its own under the rest, which the CPU converted,
	 * scaled and blended (fb_yuv, fb_over) at every frame: Camera's preview ~18 s of CPU in 30. fb_layers=0: not published.
	 */
	if (gLayers != 0) {
		/*
		 * (ml3) A dictionary: CA::WindowServer::AppleDisplay::update_display_limits copies "IOMFBNumLayers" as a CFDictionary and
		 * reads its "MaxNumLayers"; <= 1 clears the display's multi-layer flag (0x2000), anything else leaves it set. ml2's plain
		 * number failed the type check and changed nothing. ("FullFrameRequired" is in it too; left out = as before.)
		 */
		OSDictionary * numLayers = OSDictionary::withCapacity(1);

		if (numLayers != NULL) {
			setNumber(numLayers, "MaxNumLayers", gLayers);
			setProperty("IOMFBNumLayers", numLayers);
			numLayers->release();
		}
	}
out:
	OSSafeReleaseNULL(timings);
	OSSafeReleaseNULL(colors);
	OSSafeReleaseNULL(none);
	OSSafeReleaseNULL(timing);
	OSSafeReleaseNULL(horizontal);
	OSSafeReleaseNULL(vertical);
	OSSafeReleaseNULL(color);
	OSSafeReleaseNULL(refresh);
	OSSafeReleaseNULL(attributes);
	OSSafeReleaseNULL(product);
}

bool
IOMobileFramebuffer::start(IOService * provider)
{
	thread_t thread;

	if (!IOService::start(provider)) {
		return false;
	}
	if (vinfo.v_baseaddr == 0 || vinfo.v_width == 0 || vinfo.v_height == 0 || vinfo.v_depth != 32) {
		IOLog("MiniIOMobileFramebuffer: no usable boot framebuffer (%ux%u, depth %u)\n", vinfo.v_width, vinfo.v_height,
		    vinfo.v_depth);
		return false;
	}
	fLock = IOLockAlloc();
	fSwapLock = IOLockAlloc();
	if (kernel_thread_start(&IOMobileFramebuffer::presenterMain, this, &thread) != KERN_SUCCESS) {
		IOLog("MiniIOMobileFramebuffer: no thread to put frames on the panel with\n");
		return false;
	}
	thread_set_thread_name(thread, "frames to the panel");
	thread_deallocate(thread);
	fThreads = gThreads >= 1 && gThreads <= 8 ? gThreads : 1;
	if (gSmallCores && hakios_slow_cores() >= 2 && fThreads > hakios_slow_cores()) {
		fThreads = hakios_slow_cores();
	}
	fHelperLock = IOLockAlloc();
	for (unsigned i = 0; i + 1 < fThreads; i++) {
		if (kernel_thread_start(&IOMobileFramebuffer::helperMain, this, &thread) != KERN_SUCCESS) {
			fThreads = i + 1;
			break;
		}
		thread_set_thread_name(thread, "frames to the panel: a helper");
		thread_deallocate(thread);
	}
	fBase = (uint8_t *) vinfo.v_baseaddr;
	fPanelWidth = vinfo.v_width;
	fPanelHeight = vinfo.v_height;
	fRowBytes = vinfo.v_rowbytes;
	uint32_t width = kFBDefaultWidth, height = kFBDefaultHeight, ownScale = kFBDefaultScale;
	{
		IORegistryEntry * chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane);
		OSData * size = chosen ? OSDynamicCast(OSData, chosen->getProperty("display-size")) : NULL;
		OSData * scale = chosen ? OSDynamicCast(OSData, chosen->getProperty("display-scale")) : NULL;

		if (size != NULL && size->getLength() == 2 * sizeof(uint32_t)) {
			const uint32_t * pixels = (const uint32_t *) size->getBytesNoCopy();
			width = pixels[0];
			height = pixels[1];
		}
		if (scale != NULL && scale->getLength() == sizeof(uint32_t) && *(const uint32_t *) scale->getBytesNoCopy() != 0) {
			ownScale = *(const uint32_t *) scale->getBytesNoCopy();
		}
		OSSafeReleaseNULL(chosen);
	}
	if (gFBWidth != kFBNotGiven) {
		width = gFBWidth;
	}
	if (gFBHeight != kFBNotGiven) {
		height = gFBHeight;
	}
	fWidth = width ? width : fPanelWidth;
	fHeight = height ? height : fPanelHeight;
	if (gFBScale != 0 && gFBScale != ownScale) {
		static const char * const places[][2] = { { "/chosen", "display-scale" }, { "/product", "artwork-scale-factor" } };
		uint32_t scale = gFBScale;

		fWidth = fWidth / ownScale * scale;
		fHeight = fHeight / ownScale * scale;
		/* what the loader's device tree says about the scale is where MobileGestalt has it from */
		for (unsigned i = 0; i < sizeof(places) / sizeof(places[0]); i++) {
			IORegistryEntry * node = IORegistryEntry::fromPath(places[i][0], gIODTPlane);

			if (node != NULL) {
				node->setProperty(places[i][1], &scale, sizeof(scale));
				node->release();
			}
		}
	}
	fColumn = IONewZero(uint32_t, fPanelWidth);
	fColumnWeight = IONewZero(uint16_t, fPanelWidth);
	fGroupRoom = IONewZero(struct ColumnGroup, fPanelWidth / 4 + 1);        /* (none: one column at a time) */
	fDiff = gDiff != 0;
	fDiffLeft = fDiffTop = ~0u;
	fStatSameLow = UINT32_MAX;
	printf("MiniIOMobileFramebuffer: display %ux%u on a panel of %ux%u (%u bytes per row)\n", fWidth, fHeight,
	    fPanelWidth, fPanelHeight, fRowBytes);
	/* (the frame: rows of 4 bytes a pixel, padded to 64 bytes as IOSurface pads them, and a little to spare) */
	fScanLead = usToAbs(gScanLeadUs >= 1000 && gScanLeadUs <= 8000 ? gScanLeadUs : 2000);
	if (gScan) {
		scanCalibrate();
	}
	if (gDoubleBuffer || hakios_backlight_soft()) {
		vm_size_t backBufferSize = (vm_size_t) fPanelHeight * fRowBytes;
		IOBufferMemoryDescriptor * memory = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task,
		    kIODirectionInOut, backBufferSize, 64);
		if (memory != NULL) {
			fBackBufferDescriptor = memory;
			fBackBuffer = (uint8_t *) memory->getBytesNoCopy();
			bzero(fBackBuffer, backBufferSize);
			IOLog("MiniIOMobileFramebuffer: backbuffer allocated (%u KB) for double buffering\n",
			    (unsigned) (backBufferSize >> 10));
		} else {
			IOLog("MiniIOMobileFramebuffer: backbuffer allocation failed, using direct framebuffer\n");
			fBackBuffer = NULL;
			fBackBufferDescriptor = NULL;
		}
	} else {
		fBackBuffer = NULL;
		fBackBufferDescriptor = NULL;
	}
	if (fBackBuffer != NULL && hakios_backlight_soft()) {
		fLightCall = thread_call_allocate(&IOMobileFramebuffer::lightCall, this);
		gLightFramebuffer = this;
		hakios_backlight_set_redraw(&IOMobileFramebuffer::lightChanged);
		IOLog("MiniIOMobileFramebuffer: the panel's light is made here (hw.backlight, backend soft)\n");
	}

	if (gRecSeconds != 0) {
		/* one piece of physical memory: the loader will send it over USB as it lies */
		IOBufferMemoryDescriptor * memory = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task,
		    kIODirectionInOut | kIOMemoryPhysicallyContiguous, (mach_vm_size_t) gRecMegabytes << 20, ~0ULL);

		if (memory != NULL) {
			struct rec_header * header = (struct rec_header *) memory->getBytesNoCopy();

			fRecMemory = memory;
			fRecBase = (uint8_t *) header;
			fRecSize = (uint64_t) gRecMegabytes << 20;
			fRecUsed = sizeof(*header);
			bzero(header, sizeof(*header));
			memcpy(header->magic, "RWREC003", 8);
			header->width = fWidth / REC_STEP;
			header->height = fHeight / REC_STEP;
			loader_recording[0] = memory->getPhysicalSegment(0, NULL);
			loader_recording[1] = fRecUsed;
			loader_recording[2] = (uint64_t) (uintptr_t) fRecBase;
			IOLog("MiniIOMobileFramebuffer: recording %u s of the screen at %ux%u from second %u, into %u MB at %#llx%s\n",
			    gRecSeconds, header->width, header->height, gRecStart, gRecMegabytes, loader_recording[0],
			    gRecRing ? ", the last of it kept (rec_ring)" : "");
		} else {
			IOLog("MiniIOMobileFramebuffer: no memory for a recording of %u MB\n", gRecMegabytes);
		}
	}

	setProperty(kIOUserClientClassKey, "IOMobileFramebufferUserClient");
	/* for who draws with the GPU (userland/src/eagl.c): a frame need not be waited for before it is handed over */
	setProperty("HakiosWaitsForGPU", kOSBooleanTrue);
	publishModes();
	setName("disp0");
	registerService();
	return true;
}

/*
 * (12-09) The rear mirror (board/rear.c, kern.hakios.rear_mirror): every shown frame of one whole-screen BGRA surface is offered
 * (at most 60 a second); a thread of its own scales it onto the rear screen's picture -- its rows 325..951, the part not under the
 * cameras, as seen 627 wide x 596 high -- each pixel the mean of 4 samples. The surface is held (MiniIOSurfaceCopy) while read.
 */
extern "C" volatile uint8_t * hakios_rear_mirror_target(uint32_t * mode, uint32_t * turn, uint32_t * gen);
extern "C" void hakios_rear_mirror_drawn(void);
extern "C" int hakios_rear_mirror_x(void);
extern "C" kern_return_t kernel_thread_start_priority(thread_continue_t continuation, void * parameter, integer_t priority,
    thread_t * new_thread);
#define MIRROR_PANEL_COLS       596u            /* the rear picture's width (the short axis) */
#define MIRROR_PANEL_ROWS       976u
#define MIRROR_STRIDE           2384u
#define MIRROR_ROW0             0u              /* (mirror2: the whole panel; owner: the left third was empty) */
#define MIRROR_ROWS             976u
#define MIRROR_GAP_US           15000u
static IOLock *         gMirrorLock;
static MiniIOSurface *  gMirrorNext;
static uint64_t         gMirrorLast, gMirrorBusyAbs, gMirrorSaidAt;
static uint32_t         gMirrorDone, gMirrorSkipped, gMirrorSig = 0xffffffffu;
static bool             gMirrorStarted;
static uint32_t         gMirrorLine[MIRROR_PANEL_COLS];
/* (mirror2) the last frame's layout, for rear touches taken back to the main screen (hakios_rear_mirror_touch) */
static struct {
	volatile uint32_t valid, W, H, scale, outRows, outCols, rowOff, colOff, srcRow0, srcCol0, turn;
} gMirrorGeo;
static TUNABLE(uint32_t, gMirrorTouchTurn, "rear_mirror_touch", 0);
static uint32_t gMirrorTouchSaid;

static inline uint32_t
mirrorMean(uint32_t a, uint32_t b, uint32_t c, uint32_t d)
{
	uint32_t blue = (a & 0xff) + (b & 0xff) + (c & 0xff) + (d & 0xff);
	uint32_t green = (a >> 8 & 0xff) + (b >> 8 & 0xff) + (c >> 8 & 0xff) + (d >> 8 & 0xff);
	uint32_t red = (a >> 16 & 0xff) + (b >> 16 & 0xff) + (c >> 16 & 0xff) + (d >> 16 & 0xff);

	return 0xff000000u | (red >> 2) << 16 | (green >> 2) << 8 | (blue >> 2);
}

static void
mirrorPutLine(volatile uint8_t * fb, uint32_t row, const uint32_t * line)
{
	volatile uint64_t * to = (volatile uint64_t *) (fb + (size_t) row * MIRROR_STRIDE);
	const uint64_t * from = (const uint64_t *) line;

	for (uint32_t i = 0; i < MIRROR_PANEL_COLS / 2; i++) {
		to[i] = from[i];
	}
}

static void
mirrorDraw(MiniIOSurface * s)
{
	uint32_t mode, turn, gen;
	volatile uint8_t * fb = hakios_rear_mirror_target(&mode, &turn, &gen);
	const uint32_t W = s->info.width, H = s->info.height, stride = s->info.bytesPerRow;
	const uint8_t * px = (const uint8_t *) s->pixels();
	uint32_t scale, outRows, outCols, rowOff, colOff, srcRow0 = 0, srcCol0 = 0, half, sig;

	if (fb == NULL || px == NULL || W < 64 || H < 64 || W > 8192 || H > 8192 ||
	    !s->holds(0, (uint64_t) (H - 1) * stride + (uint64_t) W * 4)) {
		return;
	}
	/* (16.16) source pixels per rear pixel: the long axis (H) along the rear's rows, the short (W) along its columns */
	{
		uint32_t byRows = (uint32_t) (((uint64_t) H << 16) / MIRROR_ROWS), byCols = (uint32_t) (((uint64_t) W << 16) / MIRROR_PANEL_COLS);

		scale = mode == 2 ? (byRows < byCols ? byRows : byCols) : (byRows > byCols ? byRows : byCols);
	}
	outRows = (uint32_t) (((uint64_t) H << 16) / scale);
	outCols = (uint32_t) (((uint64_t) W << 16) / scale);
	outRows = outRows > MIRROR_ROWS ? MIRROR_ROWS : outRows;
	outCols = outCols > MIRROR_PANEL_COLS ? MIRROR_PANEL_COLS : outCols;
	srcRow0 = (H - (uint32_t) (((uint64_t) outRows * scale) >> 16)) / 2;
	{
		/* (fill) rear_mirror_x moves the part shown along the long axis, within the frame */
		int64_t moved = (int64_t) srcRow0 + hakios_rear_mirror_x();

		moved = moved < 0 ? 0 : moved > 2 * (int64_t) srcRow0 ? 2 * (int64_t) srcRow0 : moved;
		srcRow0 = (uint32_t) moved;
	}
	srcCol0 = (W - (uint32_t) (((uint64_t) outCols * scale) >> 16)) / 2;
	rowOff = (MIRROR_ROWS - outRows) / 2;
	colOff = (MIRROR_PANEL_COLS - outCols) / 2;
	half = scale >> 17;                     /* (the second sample: half a rear pixel further) */

	gMirrorGeo.W = W;
	gMirrorGeo.H = H;
	gMirrorGeo.scale = scale;
	gMirrorGeo.outRows = outRows;
	gMirrorGeo.outCols = outCols;
	gMirrorGeo.rowOff = rowOff;
	gMirrorGeo.colOff = colOff;
	gMirrorGeo.srcRow0 = srcRow0;
	gMirrorGeo.srcCol0 = srcCol0;
	gMirrorGeo.turn = turn;
	gMirrorGeo.valid = 1;
	sig = (mode | turn << 4 | gen << 8) ^ ((uint32_t) hakios_rear_mirror_x() << 20);
	if (sig != gMirrorSig) {
		/* the whole picture black once: under the cameras, the bars, whatever reard drew before */
		for (uint32_t i = 0; i < MIRROR_PANEL_COLS; i++) {
			gMirrorLine[i] = 0xff000000u;
		}
		for (uint32_t row = 0; row < MIRROR_PANEL_ROWS; row++) {
			mirrorPutLine(fb, row, gMirrorLine);
		}
		gMirrorSig = sig;
		IOLog("rear mirror: %s, turn %u: source %ux%u (stride %u) -> %u x %u at rows %u.., columns %u.. (scale %u.%02u)\n",
		    mode == 2 ? "fill" : "fit", turn, W, H, stride, outRows, outCols, MIRROR_ROW0 + rowOff, colOff, scale >> 16,
		    (scale & 0xffff) * 100 >> 16);
	}
	for (uint32_t r = 0; r < outRows; r++) {
		uint32_t rr = (turn & 1) ? outRows - 1 - r : r;
		uint32_t sr = srcRow0 + (uint32_t) (((uint64_t) rr * scale) >> 16), sr2 = sr + half < H ? sr + half : sr;
		const uint32_t * a = (const uint32_t *) (px + (size_t) sr * stride);
		const uint32_t * b = (const uint32_t *) (px + (size_t) sr2 * stride);

		/* the GPU wrote these rows: what this processor read of them before is not kept */
		for (uintptr_t line = (uintptr_t) a & ~(uintptr_t) 63; line < (uintptr_t) a + (uintptr_t) W * 4; line += 64) {
			__asm__ volatile ("dc civac, %0" : : "r" (line) : "memory");
		}
		if (sr2 != sr) {
			for (uintptr_t line = (uintptr_t) b & ~(uintptr_t) 63; line < (uintptr_t) b + (uintptr_t) W * 4; line += 64) {
				__asm__ volatile ("dc civac, %0" : : "r" (line) : "memory");
			}
		}
		__asm__ volatile ("dsb sy" ::: "memory");
		for (uint32_t c = 0; c < outCols; c++) {
			uint32_t cc = (turn & 2) ? outCols - 1 - c : c;
			uint32_t sc = srcCol0 + (uint32_t) (((uint64_t) cc * scale) >> 16), sc2 = sc + half < W ? sc + half : sc;

			gMirrorLine[colOff + c] = mirrorMean(a[sc], a[sc2], b[sc], b[sc2]);
		}
		mirrorPutLine(fb, MIRROR_ROW0 + rowOff + r, gMirrorLine);
	}
	hakios_rear_mirror_drawn();
}

static void
mirrorMain(void * arg __unused, wait_result_t wr __unused)
{
	for (;;) {
		MiniIOSurface * s;
		uint64_t began, now, us;

		IOLockLock(gMirrorLock);
		while (gMirrorNext == NULL) {
			IOLockSleep(gMirrorLock, &gMirrorNext, THREAD_UNINT);
		}
		s = gMirrorNext;
		gMirrorNext = NULL;
		IOLockUnlock(gMirrorLock);
		began = mach_absolute_time();
		mirrorDraw(s);
		MiniIOSurfaceDrop(s);
		now = mach_absolute_time();
		gMirrorBusyAbs += now - began;
		gMirrorDone++;
		absolutetime_to_nanoseconds(now - gMirrorSaidAt, &us); us /= 1000;
		if (us >= 10000000ull) {
			uint64_t busy;

			absolutetime_to_nanoseconds(gMirrorBusyAbs, &busy); busy /= 1000;
			IOLog("rear mirror: %u frames in %llu s (%u not taken in time), %llu us a frame\n", gMirrorDone, us / 1000000ull,
			    gMirrorSkipped, gMirrorDone ? busy / gMirrorDone : 0);
			gMirrorSaidAt = now;
			gMirrorBusyAbs = 0;
			gMirrorDone = gMirrorSkipped = 0;
		}
	}
}

/*
 * (mirror2, board/goodix.c in rear mode) A rear finger at X, Y (0..65535 as seen: x left to right along the panel's rows, y top
 * to bottom along its columns, which run bottom to top) taken back through the last mirrored frame's layout to the main
 * screen's point (0..65535 of its width and height). False when the mirror is off: the finger stays reard's.
 */
extern "C" bool hakios_rear_mirror_touch(uint32_t * x, uint32_t * y);
extern "C" bool
hakios_rear_mirror_touch(uint32_t * x, uint32_t * y)
{
	uint32_t mode, turn, gen, W = gMirrorGeo.W, H = gMirrorGeo.H, outRows = gMirrorGeo.outRows, outCols = gMirrorGeo.outCols;
	int64_t tx = *x > 65535 ? 65535 : *x, ty = *y > 65535 ? 65535 : *y, pr, pc, r, c;
	uint64_t mr, mc;

	if (hakios_rear_mirror_target(&mode, &turn, &gen) == NULL || !gMirrorGeo.valid || W < 2 || H < 2 || outRows == 0 || outCols == 0) {
		return false;
	}
	if (gMirrorTouchTurn & 1) {
		tx = 65535 - tx;
	}
	if (gMirrorTouchTurn & 2) {
		ty = 65535 - ty;
	}
	pr = tx * MIRROR_PANEL_ROWS / 65536;
	pc = (int64_t) MIRROR_PANEL_COLS - 1 - ty * MIRROR_PANEL_COLS / 65536;
	r = pr - (int64_t) MIRROR_ROW0 - gMirrorGeo.rowOff;
	c = pc - (int64_t) gMirrorGeo.colOff;
	r = r < 0 ? 0 : r >= outRows ? outRows - 1 : r;
	c = c < 0 ? 0 : c >= outCols ? outCols - 1 : c;
	if (gMirrorGeo.turn & 1) {
		r = outRows - 1 - r;
	}
	if (gMirrorGeo.turn & 2) {
		c = outCols - 1 - c;
	}
	mr = gMirrorGeo.srcRow0 + (((uint64_t) r * gMirrorGeo.scale) >> 16);
	mc = gMirrorGeo.srcCol0 + (((uint64_t) c * gMirrorGeo.scale) >> 16);
	mr = mr >= H ? H - 1 : mr;
	mc = mc >= W ? W - 1 : mc;
	if (gMirrorTouchSaid < 20) {
		gMirrorTouchSaid++;
		IOLog("rear mirror: touch %u, %u (as seen) -> panel row %lld col %lld -> main %llu, %llu of %u x %u\n", *x, *y, pr, pc, mc, mr,
		    W, H);
	}
	*x = (uint32_t) (mc * 65535 / (W - 1));
	*y = (uint32_t) (mr * 65535 / (H - 1));
	return true;
}

/* (the display's thread) a shown frame offered to the rear mirror */
static void
mirrorOffer(MiniIOSurface * s)
{
	uint32_t mode, turn, gen;
	MiniIOSurface * held, * old;
	uint64_t now;

	if (s == NULL || hakios_rear_mirror_target(&mode, &turn, &gen) == NULL || s->info.bytesPerElement != 4 ||
	    s->info.planeCount > 1 || s->info.pixelFormat != 0x42475241 /* 'BGRA' */ || s->info.width < 600 || s->info.height < 600) {
		return;
	}
	now = mach_absolute_time();
	if (gMirrorLast != 0 && now - gMirrorLast < usToAbs(MIRROR_GAP_US)) {
		return;
	}
	if (!gMirrorStarted) {
		thread_t thread;

		gMirrorLock = IOLockAlloc();
		if (gMirrorLock == NULL || kernel_thread_start_priority(mirrorMain, NULL, 50, &thread) != KERN_SUCCESS) {
			return;
		}
		thread_set_thread_name(thread, "rear mirror");
		thread_deallocate(thread);
		gMirrorStarted = true;
		gMirrorSaidAt = now;
	}
	held = MiniIOSurfaceCopy(s->sid);
	if (held == NULL) {
		return;
	}
	if (held != s) {
		MiniIOSurfaceDrop(held);
		return;
	}
	gMirrorLast = now;
	IOLockLock(gMirrorLock);
	old = gMirrorNext;
	gMirrorNext = held;
	IOLockWakeup(gMirrorLock, &gMirrorNext, true);
	IOLockUnlock(gMirrorLock);
	if (old != NULL) {
		gMirrorSkipped++;
		MiniIOSurfaceDrop(old);
	}
}

/* Keep a small copy of the frame that is about to be shown (the surface is the whole screen). */
void
IOMobileFramebuffer::record(MiniIOSurface * s)
{
	struct rec_header * header = (struct rec_header *) fRecBase;
	uint64_t now = mach_absolute_time(), since_first, since_start = 0, frame_size;
	struct rec_frame * frame;
	uint8_t * to;

	if (fFirstFrame == 0) {
		fFirstFrame = now;
	}
	if (fRecBase == NULL || fRecDone || s->info.width < fWidth || s->info.height < fHeight) {
		return;
	}
	absolutetime_to_nanoseconds(now - fFirstFrame, &since_first);
	if (since_first < (uint64_t) gRecStart * NSEC_PER_SEC) {
		return;
	}
	if (fRecFirst == 0) {
		uint64_t began;

		fRecFirst = now;
		absolutetime_to_nanoseconds(now, &began);
		header->began = began;
		IOLog("MiniIOMobileFramebuffer: the recording begins at %llu.%03llu s of the kernel's time (mach_absolute_time)\n",
		    began / NSEC_PER_SEC, began / NSEC_PER_MSEC % 1000);
	}
	absolutetime_to_nanoseconds(now - fRecFirst, &since_start);
	frame_size = sizeof(*frame) + (uint64_t) header->width * header->height * 3;
	if (since_start > (uint64_t) gRecSeconds * NSEC_PER_SEC || (fRecUsed + frame_size > fRecSize && !gRecRing)) {
		fRecDone = true;
		IOLog("MiniIOMobileFramebuffer: recording finished: %u frames, %llu MB\n", header->frames, fRecUsed >> 20);
		return;
	}
	if (fRecUsed + frame_size > fRecSize) {
		/* (rec_ring) round again: over the oldest, which is the next one */
		fRecUsed = sizeof(*header);
		fRecWrapped = true;
	}
	frame = (struct rec_frame *) (fRecBase + fRecUsed);
	/*
	 * The surface it came from and the low bits of its last GPU submission ride in the time's top bits -- a run is far
	 * shorter than 2^40 ns -- for telling which buffer a frame that flickers was: tools/recording.py writes them to tags.txt
	 */
	frame->nanoseconds = (since_start & ((1ull << 40) - 1)) | (uint64_t) (s->sid & 0xffff) << 40 | (uint64_t) (s->drawn & 0xff) << 56;
	to = (uint8_t *) (frame + 1);
	/* (a frame of another surface than the first, smaller, or one whose rows are not in its memory: not recorded) */
	if (header->width == 0 || header->height == 0 ||
	    !s->holds((uint64_t) ((header->height - 1) * REC_STEP + 1) * s->info.bytesPerRow,
	    (uint64_t) ((header->width - 1) * REC_STEP + 2) * 4)) {
		return;
	}
	for (uint32_t y = 0; y < header->height; y++) {
		const uint32_t * from = (const uint32_t *) (s->pixels() + (size_t) (y * REC_STEP + 1) * s->info.bytesPerRow);

		for (uint32_t x = 0; x < header->width; x++) {
			uint32_t pixel = from[x * REC_STEP + 1];        /* B G R A in memory */

			*to++ = (uint8_t) (pixel >> 16);
			*to++ = (uint8_t) (pixel >> 8);
			*to++ = (uint8_t) pixel;
		}
	}
	fRecUsed += frame_size;
	if (!fRecWrapped) {
		header->frames++;
		loader_recording[1] = fRecUsed;
	} else {
		/* the memory full of frames: all of them are handed over, from the one after this */
		header->oldest = (uint32_t) ((fRecUsed - sizeof(*header)) / frame_size);
		if (header->oldest >= header->frames) {
			header->oldest = 0;
		}
		loader_recording[1] = sizeof(*header) + (uint64_t) header->frames * frame_size;
	}
}

MiniIOSurface *
IOMobileFramebuffer::defaultSurface(void)
{
	IOLockLock(fLock);
	if (fDefaultSurface == NULL) {
		fDefaultSurface = MiniIOSurfaceCreateSimple(fWidth, fHeight, FOURCC('B', 'G', 'R', 'A'));
	}
	IOLockUnlock(fLock);
	return fDefaultSurface;
}

/*
 * Two pixels mixed: `w` of 256 of the second. Two of the four channels at a time, in one word.
 */
static inline uint32_t
blend(uint32_t a, uint32_t b, uint32_t w)
{
	uint32_t rb = ((a & 0xff00ff) * (256 - w) + (b & 0xff00ff) * w) >> 8 & 0xff00ff;
	uint32_t ga = ((a >> 8 & 0xff00ff) * (256 - w) + (b >> 8 & 0xff00ff) * w) & 0xff00ff00;

	return rb | ga;
}

/*
 * (popsicle, 2026-11-25) The same four pixels at a time, to the bit what blend() and over() give (checked against them:
 * work/agents-1125/gpu-speed/neontest). One pixel at a time with a branch in it, a frame was 6.5 ms on four cores of the
 * SM8850 while the phone was cool and 15 to 60 ms after a minute of work (logs of 25 November), and as long as it lasts
 * the GPU's next frame into that surface waits (BoardGPU.cpp, shownReading).
 */
static inline uint8x16_t
blend4(uint8x16_t a, uint8x16_t b, uint8x16_t w)
{
	uint16x8_t lo = vshll_n_u8(vget_low_u8(a), 8), hi = vshll_high_n_u8(a, 8);

	lo = vmlsl_u8(vmlal_u8(lo, vget_low_u8(b), vget_low_u8(w)), vget_low_u8(a), vget_low_u8(w));
	hi = vmlsl_high_u8(vmlal_high_u8(hi, b, w), a, w);
	return vshrn_high_n_u16(vshrn_n_u16(lo, 8), hi, 8);
}

static inline uint8x16_t
over4(uint8x16_t s, uint8x16_t d)
{
	static const uint8_t alphas[16] = { 3, 3, 3, 3, 7, 7, 7, 7, 11, 11, 11, 11, 15, 15, 15, 15 };
	uint8x16_t k = vmvnq_u8(vqtbl1q_u8(s, vld1q_u8(alphas)));
	uint16x8_t half = vdupq_n_u16(128);
	uint16x8_t lo = vmlal_u8(half, vget_low_u8(d), vget_low_u8(k)), hi = vmlal_high_u8(half, d, k);
	uint8x16_t sum = vaddq_u8(s, vshrn_high_n_u16(vshrn_n_u16(lo, 8), hi, 8));

	/* (a pixel of nothing at all leaves what is there as it is, as over() does) */
	return vbslq_u8(vreinterpretq_u8_u32(vceqzq_u32(vreinterpretq_u32_u8(s))), d, sum);
}

/* A premultiplied pixel `s` over `d` (fb_yuv). */
static inline uint32_t
over(uint32_t s, uint32_t d)
{
	uint32_t a = s >> 24, k = 255 - a;

	if (a == 255) {
		return s;
	}
	if (a == 0 && (s & 0xffffff) == 0) {
		return d;
	}
	uint32_t rb = (s & 0xff00ff) + (((d & 0xff00ff) * k + 0x800080) >> 8 & 0xff00ff);
	uint32_t ga = (s >> 8 & 0xff00ff) + (((d >> 8 & 0xff00ff) * k + 0x800080) >> 8 & 0xff00ff);

	/* (premultiplied: a channel is at most the alpha, so each sum stays within its byte) */
	return (rb & 0xff00ff) | (ga & 0xff00ff) << 8;
}

/*
 * Where the middle of the `i`th of `out` pixels falls among `in` of them, in 256ths of a pixel,
 * kept within the first and the last.
 */
static inline int64_t
sample_at(int64_t i, int64_t in, int64_t out)
{
	int64_t at = ((2 * i + 1) * in - out) * 128 / out;

	return at < 0 ? 0 : at > (in - 1) * 256 ? (in - 1) * 256 : at;
}

/*
 * The rows of one layer, from `y0` to `y1` (panel rows), as drawLayer() has worked them out:
 * scaling a whole frame takes one processor some 9 ms, so with boot-arg fb_threads=N it is shared
 * out between N of them, each with rows of its own and a row of blending of its own.
 */
struct RowJob {
	const uint8_t * pixels;
	uint32_t        stride;
	int32_t         sx, sy, sw, sh, px0, py0, px1, py1, cx0, cx1;
	int32_t         cy0, cy1;               /* the rows of [py0, py1) that are on the panel (as cx0, cx1 its columns) */
	bool            filter, unscaled, over;
	uint64_t        target;                 /* the panel's readout it is for (scanWaitRows()) */
	bool            toPanel;                /* (fb_one) each stripe drawn goes to the panel's memory at once */
	const uint8_t * chroma;                 /* a two-plane layer (drawYUV()): its chroma, `pixels` its luma; NULL: four bytes a pixel */
	uint32_t        chromaStride, chromaHeight;
	volatile uint32_t next;                 /* the next stripe nobody has taken yet (no readout to keep ahead of) */
	/* (fb_same) */
	bool            compare;                /* this job compares the picture with fSame, a block a turn, and draws nothing */
	bool            compareAll;             /* ... with nothing to compare with: every block copied and changed */
	const uint8_t * dirty;                  /* (drawing) which blocks of SAME_ROWS rows of the picture changed; NULL: all drawn */
	volatile uint32_t stripesDrawn, stripesSkipped;
};

#define STEAL_STRIPE    32                      /* rows at a time: 150 KB of the panel, within a core's own cache */

/* (fb_same) the same `n` bytes at both: 64 at a time, out at the first difference */
static bool
sameBytes(const uint8_t * a, const uint8_t * b, size_t n)
{
	size_t i = 0;

	for (; i + 64 <= n; i += 64) {
		uint8x16_t d = veorq_u8(vld1q_u8(a + i), vld1q_u8(b + i));

		d = vorrq_u8(d, veorq_u8(vld1q_u8(a + i + 16), vld1q_u8(b + i + 16)));
		d = vorrq_u8(d, veorq_u8(vld1q_u8(a + i + 32), vld1q_u8(b + i + 32)));
		d = vorrq_u8(d, veorq_u8(vld1q_u8(a + i + 48), vld1q_u8(b + i + 48)));
		if (vmaxvq_u32(vreinterpretq_u32_u8(d)) != 0) {
			return false;
		}
	}
	for (; i < n; i++) {
		if (a[i] != b[i]) {
			return false;
		}
	}
	return true;
}

/*
 * (fb_same) Block `block` of the picture (SAME_ROWS of its rows) against fSame: from the first row that differs on, copied
 * there. Each block is one drawer's, and nobody draws while the comparison runs: fSame is read and written by one at a time.
 */
void
IOMobileFramebuffer::compareBlock(const RowJob * job, uint32_t block)
{
	const size_t bytes = (size_t) job->sw * 4;
	const int32_t r0 = (int32_t) block * SAME_ROWS, r1 = r0 + SAME_ROWS < job->sh ? r0 + SAME_ROWS : job->sh;
	bool changed = job->compareAll;

	for (int32_t r = r0; r < r1; r++) {
		const uint8_t * from = job->pixels + (size_t) (job->sy + r) * job->stride + (size_t) job->sx * 4;
		uint8_t * kept = (uint8_t *) (fSame + (size_t) r * (size_t) job->sw);

		if (!changed && !sameBytes(from, kept, bytes)) {
			changed = true;
		}
		if (changed) {
			memcpy(kept, from, bytes);
		}
	}
	fSameDirty[block] = changed;
}

/*
 * (fb_same) Whether panel rows [y0, y1) read a row of the picture that changed: the rows drawRows() reads for them, from the
 * first to the last (and the one under it, which blending takes from), each way of scaling as drawRows() maps it.
 */
bool
IOMobileFramebuffer::stripeChanged(const RowJob * job, int32_t y0, int32_t y1)
{
	const int32_t span = job->py1 - job->py0;
	int64_t first, last;

	if (span <= 0 || job->sh <= 0) {
		return true;
	}
	if (job->unscaled) {
		first = y0 - job->py0;
		last = y1 - 1 - job->py0;
	} else if (job->filter) {
		first = sample_at(y0 - job->py0, job->sh, span) >> 8;
		last = (sample_at(y1 - 1 - job->py0, job->sh, span) >> 8) + 1;
	} else {
		first = (int64_t) (y0 - job->py0) * job->sh / span;
		last = (int64_t) (y1 - 1 - job->py0) * job->sh / span;
	}
	first = first < 0 ? 0 : first;
	last = last >= job->sh ? job->sh - 1 : last;
	if (last < first) {
		return true;
	}
	for (int64_t b = first / SAME_ROWS; b <= last / SAME_ROWS; b++) {
		if (job->dirty[b]) {
			return true;
		}
	}
	return false;
}

/* (fb_same) room for a picture of `pixels` and its `blocks`; false: none, the frame is drawn whole */
bool
IOMobileFramebuffer::sameRoom(size_t pixels, uint32_t blocks)
{
	if (fSame != NULL && fSamePixels >= pixels && fSameBlocks >= blocks) {
		return true;
	}
	if (fSame != NULL) {
		IODeleteData(fSame, uint32_t, fSamePixels);
	}
	if (fSameDirty != NULL) {
		IODeleteData(fSameDirty, uint8_t, fSameBlocks);
	}
	fSameValid = false;
	fSame = IONewData(uint32_t, pixels);
	fSameDirty = IONewData(uint8_t, blocks);
	if (fSame == NULL || fSameDirty == NULL) {
		if (fSame != NULL) {
			IODeleteData(fSame, uint32_t, pixels);
		}
		if (fSameDirty != NULL) {
			IODeleteData(fSameDirty, uint8_t, blocks);
		}
		fSame = NULL;
		fSameDirty = NULL;
		fSamePixels = fSameBlocks = 0;
		return false;
	}
	fSamePixels = pixels;
	fSameBlocks = blocks;
	IOLog("MiniIOMobileFramebuffer: fb_same: %lu KB for the picture last drawn, %u blocks of %u rows\n",
	    (unsigned long) (pixels * 4 >> 10), blocks, SAME_ROWS);
	return true;
}

void
IOMobileFramebuffer::drawRows(const RowJob * job, int32_t y0, int32_t y1, uint32_t * blendRow)
{
	const uint8_t * pixels = job->pixels;
	uint32_t stride = job->stride;
	int32_t sx = job->sx, sy = job->sy, sw = job->sw, sh = job->sh;
	int32_t px0 = job->px0, py0 = job->py0, py1 = job->py1, cx0 = job->cx0, cx1 = job->cx1;
	bool filter = job->filter;
	bool timely = scanWaitRows(y0 > 0 ? y0 : 0, y1, job->target);

	for (int32_t y = y0; y < y1; y++) {
		const uint32_t * from;
		uint32_t * to;

		if (y < 0 || (uint32_t) y >= fPanelHeight) {
			continue;
		}
		to = (uint32_t *) ((fBackBuffer ? fBackBuffer : fBase) + (size_t) y * fRowBytes);
		if (job->unscaled) {
			/* not scaled at all */
			if (job->over) {
				const uint32_t * row = (const uint32_t *) (pixels + (size_t) (sy + y - py0) * stride) + sx;

				for (int32_t x = 0; x < sw; x++) {
					to[px0 + x] = over(row[x], to[px0 + x]);
				}
				continue;
			}
			memcpy(to + px0, pixels + (size_t) (sy + y - py0) * stride + (size_t) sx * 4, (size_t) sw * 4);
			continue;
		}
		if (filter) {
			int64_t at = sample_at(y - py0, sh, py1 - py0);
			uint32_t row = (uint32_t) (at >> 8), weight = (uint32_t) (at & 255);
			const uint32_t * upper = (const uint32_t *) (pixels + (size_t) (sy + row) * stride) + sx;

			if (weight == 0 || row + 1 >= (uint32_t) sh) {
				from = upper;
			} else {
				const uint32_t * lower = (const uint32_t *) (pixels + (size_t) (sy + row + 1) * stride) + sx;
				uint32_t first = fColumn[cx0], last = fColumn[cx1 - 1] + 1 < (uint32_t) sw ? fColumn[cx1 - 1] + 1 : fColumn[cx1 - 1];

				uint32_t * __restrict mixed = blendRow;
				uint32_t c = first;

				if (gNeon) {
					uint8x16_t w = vdupq_n_u8((uint8_t) weight);

					for (; c + 4 <= last + 1; c += 4) {
						vst1q_u32(mixed + c, vreinterpretq_u32_u8(blend4(vreinterpretq_u8_u32(vld1q_u32(upper + c)),
						    vreinterpretq_u8_u32(vld1q_u32(lower + c)), w)));
					}
				}
				for (; c <= last; c++) {
					uint32_t a = upper[c], b = lower[c];

					mixed[c] = a == b ? a : blend(a, b, weight);           /* (most of a screen is the same as next to it) */
				}
				from = blendRow;
			}
		} else {
			from = (const uint32_t *) (pixels + (size_t) (sy + (int64_t) (y - py0) * sh / (py1 - py0)) * stride);
		}
		if (fDiff) {
			for (int32_t x = cx0; x < cx1; x++) {
				uint32_t value = filter ? blend(from[fColumn[x]], from[fColumn[x] + (fColumnWeight[x] != 0)], fColumnWeight[x]) :
				    from[fColumn[x]];

				if (to[x] != value) {
					fDiffPixels++;
					fDiffLeft = (uint32_t) x < fDiffLeft ? (uint32_t) x : fDiffLeft;
					fDiffRight = (uint32_t) x > fDiffRight ? (uint32_t) x : fDiffRight;
					fDiffTop = (uint32_t) y < fDiffTop ? (uint32_t) y : fDiffTop;
					fDiffBottom = (uint32_t) y > fDiffBottom ? (uint32_t) y : fDiffBottom;
				}
			}
		}
		if (filter) {
			const uint32_t * __restrict column = fColumn + cx0;
			const uint16_t * __restrict weights = fColumnWeight + cx0;
			uint32_t * __restrict out = to + cx0;

			uint32_t i = 0, n = (uint32_t) (cx1 - cx0);

			for (; fGroups != NULL && i + 4 <= n; i += 4) {
				const struct ColumnGroup * g = &fGroups[i / 4];
				uint8x16x2_t eight;
				uint8x16_t value;

				if (g->first + 8 > (uint32_t) sw) {
					break;          /* (eight pixels from there would be past the row's end: the rest one at a time) */
				}
				eight.val[0] = vreinterpretq_u8_u32(vld1q_u32(from + g->first));
				eight.val[1] = vreinterpretq_u8_u32(vld1q_u32(from + g->first + 4));
				value = blend4(vqtbl2q_u8(eight, vld1q_u8(g->left)), vqtbl2q_u8(eight, vld1q_u8(g->right)), vld1q_u8(g->weight));
				if (job->over) {
					value = over4(value, vreinterpretq_u8_u32(vld1q_u32(out + i)));
				}
				vst1q_u32(out + i, vreinterpretq_u32_u8(value));
			}
			for (; i < n; i++) {
				uint32_t c = column[i], w = weights[i], a = from[c];
				uint32_t value = w == 0 || a == from[c + 1] ? a : blend(a, from[c + 1], w);

				out[i] = job->over ? over(value, out[i]) : value;
			}
		} else if (job->over) {
			for (int32_t x = cx0; x < cx1; x++) {
				to[x] = over(from[fColumn[x]], to[x]);
			}
		} else {
			for (int32_t x = cx0; x < cx1; x++) {
				to[x] = from[fColumn[x]];
			}
		}
	}
	if (!timely || !scanInTime(y0 > 0 ? y0 : 0, job->target)) {
		__atomic_fetch_add(&fScanLate, 1, __ATOMIC_RELAXED);
	}
}

/* Rows [y0, y1) of a two-plane layer (drawYUV()): fColumn has the luma's column, and the chroma's byte in its upper half. */
void
IOMobileFramebuffer::drawYUVRows(const RowJob * job, int32_t y0, int32_t y1)
{
	bool timely = scanWaitRows(y0 > 0 ? y0 : 0, y1, job->target);

	for (int32_t y = y0; y < y1; y++) {
		const int32_t row = job->sy + (int32_t) ((int64_t) (y - job->py0) * job->sh / (job->py1 - job->py0));
		const uint8_t * yl = job->pixels + (size_t) row * job->stride;
		const uint8_t * cl = job->chroma + (size_t) (row / 2 < (int32_t) job->chromaHeight ? row / 2 :
		    (int32_t) job->chromaHeight - 1) * job->chromaStride;
		uint32_t * to = (uint32_t *) ((fBackBuffer ? fBackBuffer : fBase) + (size_t) y * fRowBytes);

		for (int32_t x = job->cx0; x < job->cx1; x++) {
			const uint32_t at = fColumn[x];
			const uint8_t * c = cl + (at >> 16);
			const int32_t yv = fYUVLuma[yl[at & 0xffff]];
			int32_t r = yv + fYUVTable[0][c[1]];
			int32_t g = yv - ((fYUVTable[1][c[0]] + fYUVTable[2][c[1]]) >> 8);
			int32_t b = yv + fYUVTable[3][c[0]];

			r = r < 0 ? 0 : r > 255 ? 255 : r;
			g = g < 0 ? 0 : g > 255 ? 255 : g;
			b = b < 0 ? 0 : b > 255 ? 255 : b;
			to[x] = 0xff000000u | (uint32_t) r << 16 | (uint32_t) g << 8 | (uint32_t) b;
		}
	}
	if (!timely || !scanInTime(y0 > 0 ? y0 : 0, job->target)) {
		__atomic_fetch_add(&fScanLate, 1, __ATOMIC_RELAXED);
	}
}

/*
 * Share `share` of fThreads of a layer's rows. Written for a readout of the panel (job->target), the
 * shares are stripes taken in turn, so that all the drawers go down the frame together, top first,
 * ahead of the readout that comes down after them: the top of the frame is done almost at once and
 * the frame needs to be begun only a little before its readout. Without, each share is one block.
 */
#define SCAN_STRIPE     16

void
IOMobileFramebuffer::drawShare(const RowJob * job, unsigned share, uint32_t * blendRow)
{
	if (job->target == 0) {
		/*
		 * (popsicle, 2026-11-25) stripes taken by whoever is free, not a quarter each: the drawers are bound to a core each
		 * (bindDrawer()), and a frame was as late as the one whose core had interrupts or somebody else to run.
		 */
		for (;;) {
			if (job->compare) {
				/* (fb_same) a block of the picture a turn, not a stripe of the panel */
				uint32_t block = __atomic_fetch_add(&((RowJob *) (uintptr_t) job)->next, 1, __ATOMIC_RELAXED);

				if ((int64_t) block * SAME_ROWS >= job->sh) {
					return;
				}
				compareBlock(job, block);
				continue;
			}
			int32_t y0 = job->cy0 + (int32_t) __atomic_fetch_add(&((RowJob *) (uintptr_t) job)->next, 1, __ATOMIC_RELAXED) * STEAL_STRIPE;
			int32_t y1 = y0 + STEAL_STRIPE < job->cy1 ? y0 + STEAL_STRIPE : job->cy1;

			if (y0 >= job->cy1) {
				return;
			}
			if (job->dirty != NULL) {
				/* (fb_same) none of its rows of the picture changed: the panel has this stripe already */
				if (!stripeChanged(job, y0, y1)) {
					__atomic_fetch_add(&((RowJob *) (uintptr_t) job)->stripesSkipped, 1, __ATOMIC_RELAXED);
					continue;
				}
				__atomic_fetch_add(&((RowJob *) (uintptr_t) job)->stripesDrawn, 1, __ATOMIC_RELAXED);
			}
			if (job->pixels != NULL && job->chroma != NULL) {
				drawYUVRows(job, y0, y1);
			} else if (job->pixels != NULL) {
				drawRows(job, y0, y1, blendRow);
			}
			if (job->pixels == NULL || job->toPanel) {
				toPanel(fBase + (size_t) y0 * fRowBytes, fBackBuffer + (size_t) y0 * fRowBytes, (size_t) (y1 - y0) * fRowBytes);
			}
		}
	}
	for (int32_t y = job->cy0 + (int32_t) share * SCAN_STRIPE; y < job->cy1; y += (int32_t) fThreads * SCAN_STRIPE) {
		int32_t y1 = y + SCAN_STRIPE < job->cy1 ? y + SCAN_STRIPE : job->cy1;

		if (job->chroma != NULL) {
			drawYUVRows(job, y, y1);
		} else {
			drawRows(job, y, y1, blendRow);
		}
	}
}

/* A job shared out: the helpers take their rows, this thread the first share, then waits for them. */
void
IOMobileFramebuffer::runJob(RowJob * job)
{
	job->next = 0;
	if (fThreads <= 1 || (fDiff && job->pixels != NULL) || fHelpersStarted + 1 < fThreads) {
		if (job->compare) {
			/* (fb_same: drawLayer() asks for one only with the helpers up; should it all the same) */
			for (uint32_t block = 0; (int64_t) block * SAME_ROWS < job->sh; block++) {
				compareBlock(job, block);
			}
			return;
		}
		if (job->chroma != NULL) {
			drawYUVRows(job, job->cy0, job->cy1);
		} else {
			drawRows(job, job->cy0, job->cy1, fBlendRow);
		}
		return;
	}
	IOLockLock(fHelperLock);
	fHelperJob = job;
	fHelpersBusy = fThreads - 1;
	fHelperGeneration++;
	IOLockWakeup(fHelperLock, &fHelperGeneration, false);
	IOLockUnlock(fHelperLock);
	drawShare(job, 0, fBlendRow);
	IOLockLock(fHelperLock);
	while (fHelpersBusy != 0) {
		IOLockSleep(fHelperLock, &fHelpersBusy, THREAD_UNINT);
	}
	IOLockUnlock(fHelperLock);
	fCopied = job->toPanel;
}

/* A helper of the scaling (fb_threads): waits for rows to do, does them, says so. */
void
IOMobileFramebuffer::helperMain(void * self, wait_result_t result __unused)
{
	IOMobileFramebuffer * fb = (IOMobileFramebuffer *) self;
	unsigned index;
	uint64_t done = 0;
	bool bound = false;

	IOLockLock(fb->fHelperLock);
	index = fb->fHelpersStarted++;
	IOLockUnlock(fb->fHelperLock);
	for (;;) {
		const RowJob * job;
		uint32_t * blend;

		IOLockLock(fb->fHelperLock);
		while (fb->fHelperGeneration == done) {
			IOLockSleep(fb->fHelperLock, &fb->fHelperGeneration, THREAD_UNINT);
		}
		done = fb->fHelperGeneration;
		job = fb->fHelperJob;
		IOLockUnlock(fb->fHelperLock);
		if (!bound) {
			bound = true;           /* (at the first frame: every core is up by then) */
			bindDrawer(index + 1, "a helper");
		}
		if (job->pixels == NULL && job->target != 0) {
			int32_t y0 = (int32_t) ((int64_t) fb->fPanelHeight * (index + 1) / fb->fThreads);
			int32_t y1 = (int32_t) ((int64_t) fb->fPanelHeight * (index + 2) / fb->fThreads);
			if (y1 > y0 && fb->fBackBuffer != NULL && fb->fBase != NULL) {
				bool timely = scanWaitRows(y0, y1, job->target);

				toPanel(fb->fBase + (size_t) y0 * fb->fRowBytes, fb->fBackBuffer + (size_t) y0 * fb->fRowBytes, (size_t) (y1 - y0) * fb->fRowBytes);
				if (!timely || !scanInTime(y0, job->target)) {
					__atomic_fetch_add(&fb->fScanLate, 1, __ATOMIC_RELAXED);
				}
			}
		} else {
			blend = fb->fHelperBlend[index];
			fb->drawShare(job, index + 1, blend);
		}
		IOLockLock(fb->fHelperLock);
		fb->fHelpersBusy--;
		if (fb->fHelpersBusy == 0) {
			IOLockWakeup(fb->fHelperLock, &fb->fHelpersBusy, true);
		}
		IOLockUnlock(fb->fHelperLock);
	}
}

/*
 * The model of the panel's readouts (gPanel), from its counters, watched for up to a tenth of a second:
 * two lines of one readout give the time a line takes, the beginnings of two readouts the period.
 * Anything that does not look like a command-mode panel's readout leaves the model off, and this
 * driver as it was without one.
 */
void
IOMobileFramebuffer::scanCalibrate(void)
{
	uint64_t deadline = mach_absolute_time() + usToAbs(100000), at[2] = { 0, 0 }, start = 0, now;
	uint32_t frame, line, frames[2] = { 0, 0 }, lines[2] = { 0, 0 }, firstFrame = 0;
	bool counting = false;

	if (!hakios_display_scan_start()) {
		printf("MiniIOMobileFramebuffer: panel scan: no readout counters on this board: frames written at once\n");
		return;
	}
	gPanel.lines = fPanelHeight;
	while ((now = mach_absolute_time()) < deadline) {
		if (!hakios_display_scan(&frame, &line)) {
			return;
		}
		now = mach_absolute_time();
		if (line >= 100 && line + 100 < fPanelHeight) {
			if (!counting || frame != frames[0] || line < lines[0]) {
				at[0] = now, lines[0] = line, frames[0] = frame, counting = true;    /* (a readout of its own) */
			} else if (line >= lines[0] + 400) {
				at[1] = now, lines[1] = line, frames[1] = frame;
				gPanel.line_ticks = (at[1] - at[0]) / (lines[1] - lines[0]);
				start = at[1] - (uint64_t) lines[1] * gPanel.line_ticks;
				firstFrame = frame;
				break;
			}
		}
		IODelay(40);
	}
	if (start == 0) {
		printf("MiniIOMobileFramebuffer: panel scan: no readout seen in 100 ms: frames written at once\n");
		return;
	}
	/* the beginning of a later readout, for the period */
	while ((now = mach_absolute_time()) < deadline) {
		if (!hakios_display_scan(&frame, &line)) {
			return;
		}
		now = mach_absolute_time();
		if (frame != firstFrame && line >= 100 && line + 100 < fPanelHeight) {
			uint64_t later = now - (uint64_t) line * gPanel.line_ticks, period = (later - start) / (frame - firstFrame);
			uint64_t ns;

			absolutetime_to_nanoseconds(period, &ns);
			/* (a command-mode panel's readout takes half a refresh or so; a video panel's is the refresh but its blanking) */
			if (ns < NSEC_PER_SEC / 130 || ns > NSEC_PER_SEC / 45 ||
			    gPanel.line_ticks * fPanelHeight >= (hakios_display_scan_video() ? period : period * 9 / 10)) {
				printf("MiniIOMobileFramebuffer: panel scan: implausible (%llu us a refresh, %llu us a readout): "
				    "frames written at once\n", ns / 1000, micros(gPanel.line_ticks * fPanelHeight));
				return;
			}
			gPanel.period = period;
			gPanel.start = gPanel.ref_start = later;
			gPanel.frame = gPanel.ref_frame = frame;
			gPanel.ok = true;
			printf("MiniIOMobileFramebuffer: panel scan: a refresh every %llu us, read out in %llu us (%llu ns a line): "
			    "frames go to the panel between its readouts, the window server's refresh is the panel's\n", ns / 1000,
			    micros(gPanel.line_ticks * fPanelHeight), micros(gPanel.line_ticks * 1000));
			return;
		}
		IODelay(40);
	}
	printf("MiniIOMobileFramebuffer: panel scan: no second readout in 100 ms: frames written at once\n");
}
/*
 * (backend soft) The light has changed: the frame in memory shown again, darkened as it now is, at
 * once and not only with the next frame (a still screen may not get one for minutes). Under the lock
 * show() draws under, one processor: the helpers belong to show().
 */
void
IOMobileFramebuffer::lightChanged(void)
{
	if (gLightFramebuffer != NULL && gLightFramebuffer->fLightCall != NULL) {
		thread_call_enter(gLightFramebuffer->fLightCall);
	}
}

void
IOMobileFramebuffer::lightCall(thread_call_param_t self, thread_call_param_t unused __unused)
{
	((IOMobileFramebuffer *) self)->redrawForLight();
}

void
IOMobileFramebuffer::redrawForLight(void)
{
	IOLockLock(fLock);
	if (fBackBuffer != NULL && fGraphics) {
		toPanel(fBase, fBackBuffer, (size_t) fPanelHeight * fRowBytes);
	}
	IOLockUnlock(fLock);
}

void
IOMobileFramebuffer::copyBackBuffer(void)
{
	if (fBackBuffer == NULL || !fGraphics || fCopied) {
		return;
	}
	if (fThreads <= 1 || fHelpersStarted + 1 < fThreads) {
		bool timely = scanWaitRows(0, (int32_t) fPanelHeight, fScanTarget);

		toPanel(fBase, fBackBuffer, (size_t) fPanelHeight * fRowBytes);
		if (!timely || !scanInTime(0, fScanTarget)) {
			__atomic_fetch_add(&fScanLate, 1, __ATOMIC_RELAXED);
		}
		return;
	}
	RowJob copyJob;
	bzero(&copyJob, sizeof(copyJob));
	copyJob.pixels = NULL;
	copyJob.target = fScanTarget;
	copyJob.cy1 = (int32_t) fPanelHeight;
	if (fScanTarget == 0) {
		runJob(&copyJob);
		return;
	}

	IOLockLock(fHelperLock);
	fHelperJob = &copyJob;
	fHelpersBusy = fThreads - 1;
	fHelperGeneration++;
	IOLockWakeup(fHelperLock, &fHelperGeneration, false);
	IOLockUnlock(fHelperLock);

	/* Thread 0 takes partition 0 */
	int32_t y0 = 0;
	int32_t y1 = (int32_t) ((int64_t) fPanelHeight / fThreads);
	bool timely = scanWaitRows(y0, y1, fScanTarget);

	toPanel(fBase, fBackBuffer, (size_t) (y1 - y0) * fRowBytes);
	if (!timely || !scanInTime(y0, fScanTarget)) {
		__atomic_fetch_add(&fScanLate, 1, __ATOMIC_RELAXED);
	}

	IOLockLock(fHelperLock);
	while (fHelpersBusy != 0) {
		IOLockSleep(fHelperLock, &fHelpersBusy, THREAD_UNINT);
	}
	IOLockUnlock(fHelperLock);
}


/* A layer whose rows would be read past its surface's memory (MiniIOSurface::holds()): said, a few times, and not drawn. */
static void
outside(MiniIOSurface * s, const char * what)
{
	static unsigned told;

	if (told++ < 8) {
		IOLog("MiniIOMobileFramebuffer: %s of surface %u (%ux%u, %u bytes a row, at %u of %u bytes) would be read past its "
		    "memory: not drawn\n", what, s->sid, s->info.width, s->info.height, s->info.bytesPerRow, s->info.offset,
		    s->info.allocSize);
	}
}

/*
 * A span of a layer's destination on the display, `at` and `length` long, as a span of the panel, [*p0, *p1). Worked out in
 * 64 bits, and a span more than 2^30 pixels off is not drawn: what is worked out from it (x - px0, px1 - px0) stays within
 * 32 bits, where a span of the client's numbers wrapped round onto the panel in 32 bits would read past the layer's rows
 * (fb_filter=0) when the panel is larger than the display (fbscale=). Whether there is a span at all.
 */
static bool
panelSpan(int32_t at, int32_t length, uint32_t display, uint32_t panel, int32_t * p0, int32_t * p1)
{
	int64_t from = (int64_t) at * panel / display, to = ((int64_t) at + length) * panel / display;

	if (to <= from || from < -(1LL << 30) || to > (1LL << 30)) {
		return false;
	}
	*p0 = (int32_t) from;
	*p1 = (int32_t) to;
	return true;
}

/*
 * fb_yuv: a rectangle of a two-plane YCbCr surface ('420f' full range, '420v' video range: luma, then interleaved
 * Cb Cr at half size each way) on the screen, by nearest neighbour, on this thread, BT.601 as CoreVideo's camera
 * buffers say. Where the layer's numbers do not make sense nothing is drawn. Whether it drew anything.
 */
bool
IOMobileFramebuffer::drawYUV(MiniIOSurface * s, const int32_t * src, const int32_t * dst)
{
	const struct minisurf_plane * luma = &s->planes[0], * chroma = &s->planes[1];
	const uint8_t * base = s->pixels();
	const bool video = s->info.pixelFormat == FOURCC('4', '2', '0', 'v');
	int32_t sx = src[0], sy = src[1], sw = src[2], sh = src[3];
	int32_t dx = dst[0], dy = dst[1], dw = dst[2], dh = dst[3];
	int32_t px0, py0, px1, py1;

	if (base == NULL || s->info.planeCount != 2 || luma->width == 0 || luma->height == 0 || chroma->width == 0 ||
	    chroma->height == 0) {
		return false;
	}
	if (sw <= 0 || sh <= 0) {
		sx = sy = 0;
		sw = (int32_t) luma->width;
		sh = (int32_t) luma->height;
	}
	if (dw <= 0 || dh <= 0) {
		dx = dy = 0;
		dw = (int32_t) fWidth;
		dh = (int32_t) fHeight;
	}
	{
		static unsigned told;

		if (told < 3) {
			told++;
			IOLog("MiniIOMobileFramebuffer: fb_yuv: surface %u '%c%c%c%c' %ux%u row %u, planes: %ux%u row %u at %u, %ux%u row %u at "
			    "%u (%u bytes an element); from %d,%d %dx%d to %d,%d %dx%d\n", s->sid, (int) (s->info.pixelFormat >> 24 & 0xff),
			    (int) (s->info.pixelFormat >> 16 & 0xff), (int) (s->info.pixelFormat >> 8 & 0xff), (int) (s->info.pixelFormat & 0xff),
			    s->info.width, s->info.height, s->info.bytesPerRow, luma->width, luma->height, luma->bytesPerRow, luma->offset,
			    chroma->width, chroma->height, chroma->bytesPerRow, chroma->offset, chroma->bytesPerElement, sx, sy, sw, sh, dx, dy,
			    dw, dh);
		}
	}
	if (sx < 0 || sy < 0 || (uint32_t) (sx + sw) > luma->width || (uint32_t) (sy + sh) > luma->height) {
		return false;
	}
	/* (the luma rows read, and the chroma rows -- half as many, the last one again past its height -- in the surface's memory) */
	{
		uint64_t chroma_row = MIN((uint32_t) (sy + sh - 1) / 2, chroma->height - 1);
		uint64_t chroma_bytes = (uint64_t) MIN((uint32_t) (sx + sw - 1) / 2, chroma->width - 1) * 2 + 2;

		if (!s->holds(luma->offset + (uint64_t) (sy + sh - 1) * luma->bytesPerRow, (uint64_t) (sx + sw)) ||
		    !s->holds(chroma->offset + chroma_row * chroma->bytesPerRow, chroma_bytes)) {
			outside(s, "a YCbCr layer");
			return false;
		}
	}
	if (!panelSpan(dx, dw, fWidth, fPanelWidth, &px0, &px1) || !panelSpan(dy, dh, fHeight, fPanelHeight, &py0, &py1)) {
		return false;
	}
	/*
	 * (popsicle, 2026-11-25) The columns and what the chroma adds worked out once, and the rows shared out as drawLayer()'s are:
	 * on this thread alone, two divisions a pixel, the camera's preview was shown 8 to 12 times a second (64 to 110 ms a frame).
	 */
	if (luma->width > 0x8000 || chroma->width > 0x4000) {
		return false;                   /* (a column and a chroma byte must fit fColumn's halves) */
	}
	RowJob job;

	bzero(&job, sizeof(job));
	job.cx0 = px0 < 0 ? 0 : px0;
	job.cx1 = px1 > (int32_t) fPanelWidth ? (int32_t) fPanelWidth : px1;
	job.cy0 = py0 < 0 ? 0 : py0;
	job.cy1 = py1 > (int32_t) fPanelHeight ? (int32_t) fPanelHeight : py1;
	if (job.cx1 <= job.cx0 || job.cy1 <= job.cy0) {
		return true;
	}
	for (int32_t x = job.cx0; x < job.cx1; x++) {
		const int32_t column = sx + (int32_t) ((int64_t) (x - px0) * sw / (px1 - px0));
		const int32_t c2 = (column / 2 < (int32_t) chroma->width ? column / 2 : (int32_t) chroma->width - 1) * 2;

		fColumn[x] = (uint32_t) column | (uint32_t) c2 << 16;
	}
	for (int32_t i = 0; i < 256; i++) {
		int32_t c = i - 128;

		if (video) {
			c = c * 255 / 224;
		}
		fYUVTable[0][i] = 359 * c >> 8;
		fYUVTable[1][i] = 88 * c;
		fYUVTable[2][i] = 183 * c;
		fYUVTable[3][i] = 454 * c >> 8;
		fYUVLuma[i] = video ? (i - 16) * 298 >> 8 : i;
	}
	job.pixels = base + luma->offset;
	job.stride = luma->bytesPerRow;
	job.chroma = base + chroma->offset;
	job.chromaStride = chroma->bytesPerRow;
	job.chromaHeight = chroma->height;
	job.sy = sy;
	job.sh = sh;
	job.py0 = py0;
	job.py1 = py1;
	job.target = fScanTarget;
	runJob(&job);
	return true;
}

/*
 * Put a rectangle of a 32-bit surface on the screen. `dst` is in display coordinates; the
 * panel may be of another size, and the layer itself may be scaled: both are done in one
 * step, bilinear (or nearest neighbour: fb_filter=0).
 */
void
IOMobileFramebuffer::drawLayer(MiniIOSurface * s, const int32_t * src, const int32_t * dst)
{
	int32_t sx = src[0], sy = src[1], sw = src[2], sh = src[3];
	int32_t dx = dst[0], dy = dst[1], dw = dst[2], dh = dst[3];
	int32_t px0, py0, px1, py1, cx0, cx1, cy0, cy1;
	bool filter = gFilter != 0;
	RowJob job;

	if (sw <= 0 || sh <= 0) {
		sx = sy = 0;
		sw = (int32_t) s->info.width;
		sh = (int32_t) s->info.height;
	}
	if (dw <= 0 || dh <= 0) {
		dx = dy = 0;
		dw = (int32_t) fWidth;
		dh = (int32_t) fHeight;
	}
	if (sx < 0 || sy < 0 || (uint32_t) (sx + sw) > s->info.width || (uint32_t) (sy + sh) > s->info.height) {
		return;
	}
	/* (the rows read are in the surface's memory: its last row's last pixel, four bytes a pixel, is) */
	if (!s->holds((uint64_t) (sy + sh - 1) * s->info.bytesPerRow, (uint64_t) (sx + sw) * 4)) {
		outside(s, "a layer");
		return;
	}
	/* the rectangle on the panel, and the part of it that is on the panel: none, nothing is drawn */
	if (!panelSpan(dx, dw, fWidth, fPanelWidth, &px0, &px1) || !panelSpan(dy, dh, fHeight, fPanelHeight, &py0, &py1)) {
		return;
	}
	/*
	 * (a layer wholly left or right of the panel has no columns, cx1 <= cx0: drawRows() would blend its rows from
	 * fColumn[cx0] to fColumn[cx1 - 1], read outside fColumn or left there by another layer -- past the surface's rows
	 * and blendRow both. One above or below the panel has no rows; of a tall one only those on the panel are gone through.)
	 */
	cx0 = px0 < 0 ? 0 : px0;
	cx1 = px1 > (int32_t) fPanelWidth ? (int32_t) fPanelWidth : px1;
	cy0 = py0 < 0 ? 0 : py0;
	cy1 = py1 > (int32_t) fPanelHeight ? (int32_t) fPanelHeight : py1;
	if (cx1 <= cx0 || cy1 <= cy0) {
		return;
	}
	/* (blending, a row of the picture mixed from two: room for it, for every one who draws rows) */
	if (filter && fBlendRowSize < (uint32_t) sw) {
		if (fBlendRow != NULL) {
			IODelete(fBlendRow, uint32_t, fBlendRowSize);
		}
		for (unsigned i = 0; i + 1 < fThreads; i++) {
			if (fHelperBlend[i] != NULL) {
				IODelete(fHelperBlend[i], uint32_t, fBlendRowSize);
			}
		}
		fBlendRowSize = (uint32_t) sw;
		fBlendRow = IONew(uint32_t, fBlendRowSize);
		for (unsigned i = 0; i + 1 < fThreads; i++) {
			fHelperBlend[i] = IONew(uint32_t, fBlendRowSize);
			if (fHelperBlend[i] == NULL && fBlendRow != NULL) {
				IODelete(fBlendRow, uint32_t, fBlendRowSize);
				fBlendRow = NULL;
			}
		}
		if (fBlendRow == NULL) {
			fBlendRowSize = 0;
		}
	}
	filter = filter && fBlendRow != NULL;
	/* which pixel of a source row each pixel of a panel row takes: worked out once, not 2.6 million times */
	for (int32_t x = cx0; x < cx1; x++) {
		if (filter) {
			int64_t at = sample_at(x - px0, sw, px1 - px0);

			fColumn[x] = (uint32_t) (at >> 8);              /* (in the blended row: from sx on) */
			fColumnWeight[x] = (uint16_t) (fColumn[x] + 1 < (uint32_t) sw ? at & 255 : 0);
		} else {
			fColumn[x] = (uint32_t) (sx + (int64_t) (x - px0) * sw / (px1 - px0));
		}
	}
	/*
	 * (the same, four columns at a time, where their eight pixels of the row are enough: not shrunk to less than half; and
	 * into ordinary memory only -- the panel's own may be device memory, where a store of 16 bytes must be aligned to 16)
	 */
	struct ColumnGroup * groups = gNeon && filter && fBackBuffer != NULL ? fGroupRoom : NULL;

	for (int32_t i = 0; groups != NULL && i + 4 <= cx1 - cx0; i += 4) {
		struct ColumnGroup * g = &groups[i / 4];

		g->first = fColumn[cx0 + i];
		for (int32_t k = 0; k < 4; k++) {
			uint32_t at = fColumn[cx0 + i + k] - g->first;

			if (fColumn[cx0 + i + k] < g->first || at > 6) {
				groups = NULL;
				break;
			}
			for (uint32_t b = 0; b < 4; b++) {
				g->left[k * 4 + b] = (uint8_t) (at * 4 + b);
				g->right[k * 4 + b] = (uint8_t) (at * 4 + 4 + b);
				g->weight[k * 4 + b] = (uint8_t) fColumnWeight[cx0 + i + k];
			}
		}
	}
	fGroups = groups;
	bzero(&job, sizeof(job));
	job.pixels = s->pixels();
	job.stride = s->info.bytesPerRow;
	job.sx = sx;
	job.sy = sy;
	job.sw = sw;
	job.sh = sh;
	job.px0 = px0;
	job.py0 = py0;
	job.px1 = px1;
	job.py1 = py1;
	job.cx0 = cx0;
	job.cx1 = cx1;
	job.cy0 = cy0;
	job.cy1 = cy1;
	job.filter = filter;
	job.unscaled = px1 - px0 == sw && py1 - py0 == sh && px0 >= 0 && (uint32_t) px1 <= fPanelWidth;
	job.target = fScanTarget;
	job.over = fOver;
	job.toPanel = fOnlyLayer && gOnePass && fBackBuffer != NULL && job.target == 0 && cx0 == 0 && cy0 == 0 &&
	    cx1 == (int32_t) fPanelWidth && cy1 == (int32_t) fPanelHeight;
	/*
	 * fb_same: the whole panel is this one layer's, each stripe drawn straight to it, nothing laid over: a stripe whose rows of the
	 * picture are as they were last time, drawn the same way, is on the panel already. Anything else -- another way of drawing, a
	 * frame of other layers, a black one -- leaves fSameValid false (show()), and the next frame is compared with nothing.
	 */
	if (gSame && job.toPanel && !job.over && !fDiff && fThreads > 1 && fHelpersStarted + 1 >= fThreads) {
		const int32_t key[11] = { sx, sy, sw, sh, px0, py0, px1, py1, filter, job.unscaled, groups != NULL };
		const uint32_t blocks = (uint32_t) ((sh + SAME_ROWS - 1) / SAME_ROWS);

		if (fSameRest > 0) {
			fSameRest--;            /* (drawn whole, not compared: fSame is no longer what the panel has) */
		} else if (sameRoom((size_t) sw * (size_t) sh, blocks)) {
			RowJob compare;
			uint32_t changed = 0, low = UINT32_MAX, high = 0;

			memcpy(&compare, &job, sizeof(compare));
			compare.compare = true;
			compare.compareAll = !fSameValid || memcmp(key, fSameKey, sizeof(key)) != 0;
			compare.toPanel = false;
			runJob(&compare);
			memcpy(fSameKey, key, sizeof(key));
			for (uint32_t b = 0; b < blocks; b++) {
				if (fSameDirty[b]) {
					changed++;
					low = b < low ? b : low;
					high = b;
				}
			}
			if (!compare.compareAll && changed != 0) {
				fStatSameLow = low < fStatSameLow ? low : fStatSameLow;
				fStatSameHigh = high > fStatSameHigh ? high : fStatSameHigh;
			}
			if (!compare.compareAll && (uint64_t) changed * 10 >= (uint64_t) blocks * 9) {
				fSameRest = SAME_REST;
			}
			job.dirty = fSameDirty;
			fSameUsed = true;
		}
	}
	runJob(&job);
	if (job.dirty != NULL) {
		fStatSameFrames++;
		fStatSameStripes += job.stripesDrawn + job.stripesSkipped;
		fStatSameSkipped += job.stripesSkipped;
		fStatSameWhole += job.stripesDrawn == 0 && job.stripesSkipped != 0;
	}
}

/*
 * How evenly the frames of the last seconds came: how many followed the one before within the
 * time of one refresh at 120, 60, 40 and 30 a second, and the times half and 95 in 100 of them
 * stayed under. With the lock held.
 */
void
IOMobileFramebuffer::reportFrameTimes(void)
{
	static const uint32_t limits[] = { 10, 18, 26, 35, FRAME_TIMES + 1 };
	uint32_t within[sizeof(limits) / sizeof(limits[0])] = { 0 }, total = 0, sum = 0, half = 0, most = 0;

	for (uint32_t ms = 0; ms <= FRAME_TIMES; ms++) {
		for (uint32_t i = 0; i < sizeof(limits) / sizeof(limits[0]); i++) {
			if (ms < limits[i]) {
				within[i] += fFrameTimes[ms];
				break;
			}
		}
		total += fFrameTimes[ms];
	}
	for (uint32_t ms = 0; ms <= FRAME_TIMES && total != 0; ms++) {
		sum += fFrameTimes[ms];
		if (half == 0 && 2 * sum >= total) {
			half = ms + 1;
		}
		if (most == 0 && 100 * sum >= 95 * total) {
			most = ms + 1;
		}
	}
	if (total != 0) {
		IOLog("MiniIOMobileFramebuffer: from one frame to the next: %u times under 10 ms, %u under 18, %u under 26, %u under 35, "
		    "%u longer (the longest %u ms); half under %u ms, 95 in 100 under %u ms; %u pauses\n", within[0], within[1],
		    within[2], within[3], within[4], fFrameLongest, half, most, fFramePauses);
	}
	bzero(fFrameTimes, sizeof(fFrameTimes));
	fFramePauses = fFrameLongest = 0;
}

/* SwapEnd: the swap is handed to the thread that puts frames on the panel, as soon as that has no other waiting. */
void
IOMobileFramebuffer::present(const uint8_t * swap)
{
	AbsoluteTime deadline;

	uint64_t now = mach_absolute_time(), period, pause;

	/* (a frame that is late on the panel was late here already, or it was not: for telling whose it is) */
	nanoseconds_to_absolutetime(NSEC_PER_SEC / refreshHz() * 5 / 4, &period);
	nanoseconds_to_absolutetime(FRAME_PAUSE * NSEC_PER_MSEC, &pause);
	clock_interval_to_deadline(SWAP_HELD_MS, kMillisecondScale, &deadline);
	if (gTouchLat) {
		hakios_tl("tl: s %u at %llu\n", swapWord(swap, SWAP_ID), micros(now));
	}
	MiniIOSurface * replaced[SWAP_LAYERS] = { NULL, NULL, NULL, NULL };

	IOLockLock(fSwapLock);
	/* (fb_keep: what this swap gives and takes away, also when it is then lost below: the next one is to be whole) */
	if (gKeepLayers != 0) {
		const uint32_t given = swapWord(swap, SWAP_LAYERS_SET);
		const bool other = fKeptPid != proc_selfpid();

		fKeptPid = proc_selfpid();
		for (unsigned layer = 0; layer < SWAP_LAYERS; layer++) {
			uint32_t sid = swapWord(swap, SWAP_SURFACE(layer));

			if (!other && sid == 0 && (given & 1u << layer) == 0) {
				continue;
			}
			replaced[layer] = fKept[layer].surface;
			fKept[layer].surface = sid != 0 ? MiniIOSurfaceCopy(sid) : NULL;
			fKept[layer].sid = sid;
			fKept[layer].enabled = swapWord(swap, SWAP_ENABLED(layer));
			memcpy(fKept[layer].source, swap + SWAP_SOURCE(layer), sizeof(fKept[layer].source));
			memcpy(fKept[layer].dest, swap + SWAP_DEST(layer), sizeof(fKept[layer].dest));
		}
	}
	fStatSwapsLate += fSwapTime != 0 && now - fSwapTime > period && now - fSwapTime < pause;
	fSwapTime = now;
	fStatHeld += fSwapsWaiting >= swapQueue();
	while (fSwapsWaiting >= swapQueue()) {
		if (IOLockSleepDeadline(fSwapLock, &fSwapsWaiting, deadline, THREAD_UNINT) == THREAD_TIMED_OUT &&
		    fSwapsWaiting >= swapQueue()) {
			fStatLost++;                    /* (the GPU has stopped answering: the frame before is waiting for it) */
			IOLockUnlock(fSwapLock);
			for (unsigned layer = 0; layer < SWAP_LAYERS; layer++) {
				MiniIOSurfaceDrop(replaced[layer]);
			}
			return;
		}
	}
	unsigned slot = (fSwapFirst + fSwapsWaiting) % SWAP_QUEUE;

	memcpy(fSwap[slot], swap, SWAP_SIZE);
	for (unsigned layer = 0; layer < SWAP_LAYERS; layer++) {
		uint32_t sid = swapWord(swap, SWAP_SURFACE(layer));

		if (gKeepLayers != 0 && sid == 0 && (swapWord(swap, SWAP_LAYERS_SET) & 1u << layer) == 0 &&
		    fKept[layer].surface != NULL) {
			/* (its bit in SWAP_LAYERS_SET stays clear: show() knows it by that) */
			sid = fKept[layer].sid;
			memcpy(fSwap[slot] + SWAP_SURFACE(layer), &sid, sizeof(sid));
			memcpy(fSwap[slot] + SWAP_ENABLED(layer), &fKept[layer].enabled, sizeof(fKept[layer].enabled));
			memcpy(fSwap[slot] + SWAP_SOURCE(layer), fKept[layer].source, sizeof(fKept[layer].source));
			memcpy(fSwap[slot] + SWAP_DEST(layer), fKept[layer].dest, sizeof(fKept[layer].dest));
		}
		fSwapSurfaces[slot][layer] = sid != 0 ? MiniIOSurfaceCopy(sid) : NULL;
	}
	fSwapsWaiting++;
	IOLockWakeup(fSwapLock, fSwap, true);
	IOLockUnlock(fSwapLock);
	/* (out of the lock: the last hold frees the surface) */
	for (unsigned layer = 0; layer < SWAP_LAYERS; layer++) {
		MiniIOSurfaceDrop(replaced[layer]);
	}
}

void
IOMobileFramebuffer::presenterMain(void * self, wait_result_t result __unused)
{
	((IOMobileFramebuffer *) self)->presenter();
}

void
IOMobileFramebuffer::presenter(void)
{
	static uint8_t swap[SWAP_SIZE];         /* (one thread) */
	MiniIOSurface * surfaces[SWAP_LAYERS];
	bool bound = false;

	for (;;) {
		IOLockLock(fSwapLock);
		while (fSwapsWaiting == 0) {
			IOLockSleep(fSwapLock, fSwap, THREAD_UNINT);
		}
		memcpy(swap, fSwap[fSwapFirst], SWAP_SIZE);
		memcpy(surfaces, fSwapSurfaces[fSwapFirst], sizeof(surfaces));
		IOLockUnlock(fSwapLock);
		if (!bound) {
			bound = true;           /* (at the first frame: every core is up by then) */
			bindDrawer(0, "the presenter");
		}
		show(swap, surfaces);
		for (unsigned layer = 0; layer < SWAP_LAYERS; layer++) {
			if (surfaces[layer] != NULL) {
				MiniIOSurfaceDrop(surfaces[layer]);
			}
		}
		MiniIOSurfaceClearKept();               /* (the next frame is some milliseconds away) */
	}
}

/* A swap's surfaces onto the panel, once the GPU is done with them. */
void
IOMobileFramebuffer::show(const uint8_t * swap, MiniIOSurface ** surfaces)
{
	uint32_t set = swapWord(swap, SWAP_LAYERS_SET);
	uint64_t began = mach_absolute_time(), nanos, ready, shown, composed, drawn;
	uint32_t layers = 0;
	MiniIOSurface * recorded = NULL;
	bool report;

	/*
	 * A swap can come before the GPU work that draws its surface has reached the kernel (the render server swaps once its
	 * command buffer is scheduled, and the runtime or Turnip may hand it over later): the surface's last submission is then the one
	 * of its frame two or three swaps ago, long done, and that old picture went on the panel -- the flicker of everything that moves
	 * (still frames are the same picture). A surface whose last submission has not changed since it was last shown is waited for, up
	 * to SWAP_NEW_MS, to be named by a newer one; then for the GPU, as before.
	 */
	for (unsigned layer = 0; layer < SWAP_LAYERS; layer++) {
		MiniIOSurface * s = surfaces[layer];
		unsigned slot;

		if (s == NULL || (gKeepLayers != 0 && (set & 1u << layer) == 0)) {
			continue;       /* (a layer kept: shown already, no new work for it is to come) */
		}
		for (slot = 0; slot < SHOWN_SLOTS && fShown[slot].sid != s->sid; slot++) {
		}
		if (slot < SHOWN_SLOTS && fShown[slot].drawn == s->drawn && s->drawn != 0) {
			uint64_t waited = 0;

			while (s->drawn == fShown[slot].drawn && waited < SWAP_NEW_MS) {
				IOSleep(1);
				waited++;
			}
			fStatStale++;
			if (s->drawn == fShown[slot].drawn) {
				fStatStaleShown++;
			}
		}
		if (slot == SHOWN_SLOTS) {
			slot = fShownNext++ % SHOWN_SLOTS;
			fShown[slot].sid = s->sid;
		}
		fShown[slot].drawn = s->drawn;
	}
	for (unsigned layer = 0; layer < SWAP_LAYERS; layer++) {
		if (surfaces[layer] != NULL && !MiniIOSurfaceDrawn(surfaces[layer], SWAP_GPU_MS)) {
			static unsigned unfinishedReports;

			if (unfinishedReports < 4) {
				unfinishedReports++;
				/* (printf, as the swap lines below: a serial console shows them) */
				printf("MiniIOMobileFramebuffer: swap %u: the GPU is not done with surface %u after %u ms; dropped, the "
				    "frame on the panel stays\n", swapWord(swap, SWAP_ID), swapWord(swap, SWAP_SURFACE(layer)), SWAP_GPU_MS);
			}
			fStatWaiting += mach_absolute_time() - began;
			/* nothing of it is read: only its queue slot is given back (the presenter drops its surfaces) */
			IOLockLock(fSwapLock);
			fSwapFirst = (fSwapFirst + 1) % SWAP_QUEUE;
			fSwapsWaiting--;
			fStatLost++;
			IOLockWakeup(fSwapLock, &fSwapsWaiting, true);
			IOLockUnlock(fSwapLock);
			return;
		}
	}
	fStatWaiting += mach_absolute_time() - began;
	began = ready = mach_absolute_time();
	if (gOnTheBeat) {
		uint64_t period, aim, next;

		nanoseconds_to_absolutetime(NSEC_PER_SEC / refreshHz(), &period);
		aim = period * 3 / 8;
		next = fReady;
		fReady = began;
		if (fBeat == 0 || began - next > period * 3 / 2) {
			fBeat = began;
		} else {
			for (next = fBeat + period; next < began; next += period) {
			}
			if (next - began > aim) {
				next -= (next - began - aim) / 8;
			} else {
				next += (aim - (next - began)) / 8;
			}
			clock_delay_until(next);
			fBeat = next;
			fStatOnBeat++;
			fStatBeatWait += mach_absolute_time() - began;
			began = mach_absolute_time();
		}
	}
	shown = began;
	/*
	 * The panel's readout this frame is for: the first that begins a lead after now. The lead grows
	 * by half a millisecond after a frame with a stripe written too late for it, and shrinks by a
	 * tenth of one after 60 frames in a row in time (a video panel: after 10): as little delay as
	 * there is room for. (A video panel's next readout begins as this one ends; a lead grown to 4.9 ms
	 * by 4 late frames in 1591 had every other frame miss the readout after it: the home screen's pages
	 * at 56 frames a second, logs/103400-run.log.)
	 */
	fScanTarget = 0;
	fScanLate = 0;
	if (gPanel.ok && fGraphics) {
		scanObserve();
		if (gPanel.ok) {
			uint64_t target = scanNextStart(began + fScanLead);

			/*
			 * Never the readout the frame before is for: that one would never be seen, written over
			 * before its readout. The one after it, then -- its stripes wait for that readout to
			 * pass, and the window server, its swap held meanwhile, keeps to the panel's pace.
			 */
			if (fScanLastTarget != 0 && target < fScanLastTarget + gPanel.period / 2) {
				target = fScanLastTarget + gPanel.period;
			}
			fScanTarget = fScanLastTarget = target;
		}
	}
	IOLockLock(fLock);
	if (fLastFrame != 0) {
		absolutetime_to_nanoseconds(began - fLastFrame, &nanos);
		nanos /= NSEC_PER_MSEC;
		if (nanos >= FRAME_PAUSE) {
			fFramePauses++;
		} else {
			fFrameTimes[nanos < FRAME_TIMES ? nanos : FRAME_TIMES]++;
			fFrameLongest = nanos > fFrameLongest ? (uint32_t) nanos : fFrameLongest;
		}
	}
	fLastFrame = began;
	report = fSwapsShown < 8;
	if (report) {
		printf("MiniIOMobileFramebuffer: swap %u (#%u): surfaces %u %u %u %u, layers set 0x%x cleared 0x%x\n",
		    swapWord(swap, SWAP_ID), fSwapsShown, swapWord(swap, SWAP_SURFACE(0)), swapWord(swap, SWAP_SURFACE(1)),
		    swapWord(swap, SWAP_SURFACE(2)), swapWord(swap, SWAP_SURFACE(3)), set, swapWord(swap, SWAP_LAYERS_CLEARED));
	}
	fOver = false;
	fCopied = false;
	fSameUsed = false;
	fOnlyLayer = surfaces[0] != NULL;
	for (unsigned layer = 1; layer < SWAP_LAYERS; layer++) {
		fOnlyLayer = fOnlyLayer && swapWord(swap, SWAP_SURFACE(layer)) == 0;
	}
	/*
	 * fb_direct=1 (popsicle, 2026-12-07): a frame of one whole-display BGRA layer is not copied: the display's pipes read the
	 * surface themselves and scale it (board/backlight.c hakios_dd_show). The surface is held, and marked as read (the GPU does
	 * not draw into it), until the frame after it is on the panel. Any other frame puts the pipes back on the panel's memory and
	 * is drawn as before, compared with nothing (fb_same).
	 */
	bool direct = false, undirect = false;
	if (gDirect) {
		MiniIOSurface * s = surfaces[0];
		int32_t src[4], dst[4];

		memcpy(src, swap + SWAP_SOURCE(0), sizeof(src));
		memcpy(dst, swap + SWAP_DEST(0), sizeof(dst));
		if (fOnlyLayer && fGraphics && s != NULL && gRecSeconds == 0 && s->info.bytesPerElement == 4 && s->info.planeCount <= 1 &&
		    s->info.pixelFormat == 0x42475241 /* 'BGRA' */ && src[0] == 0 && src[1] == 0 && (uint32_t) src[2] == s->info.width &&
		    (uint32_t) src[3] == s->info.height && dst[0] == 0 && dst[1] == 0 && (uint32_t) dst[2] == fWidth &&
		    (uint32_t) dst[3] == fHeight && s->pixels() != NULL && s->info.height != 0 &&
		    s->holds(0, (uint64_t) (s->info.height - 1) * s->info.bytesPerRow + (uint64_t) s->info.width * 4)) {
			MiniIOSurface * held = MiniIOSurfaceCopy(s->sid);

			/*
			 * (dd2) Not marked as read (shownReading) while the display shows it: every GPU submission naming the shown surface
			 * then waited up to 30 ms (GPU_SHOWN_WAIT_MS) -- dd1, 20 frames a second, "laggy". Not needed either: the swap is
			 * given back only once the display has taken the next frame (hakios_dd_show waits for the flush), so the window
			 * server never draws into the one being shown.
			 */
			if (held == s) {
				if (held->drawn == 0) {
					/* drawn by a processor, not the GPU: what it wrote may be in its cache yet */
					uintptr_t from = (uintptr_t) held->pixels(), to = from + (uintptr_t) held->info.height * held->info.bytesPerRow;

					for (uintptr_t line = from & ~(uintptr_t) 63; line < to; line += 64) {
						__asm__ volatile ("dc cvac, %0" : : "r" (line) : "memory");
					}
					__asm__ volatile ("dsb sy" ::: "memory");
				}
				direct = hakios_dd_show(held->pixels(), held->info.width, held->info.height, held->info.bytesPerRow);
				if (direct) {
					mirrorOffer(held);      /* (12-09) the rear mirror */
				}
			}
			if (direct) {
				if (fDirect != NULL) {
					MiniIOSurfaceDrop(fDirect);
				}
				fDirect = held;
				fStatDirect++;
				layers = 1;
			} else if (held != NULL) {
				MiniIOSurfaceDrop(held);
			}
		}
		if (!direct && fGraphics) {
			/*
			 * (12-07, multi-layer step 1) What a frame the display does not take looks like: every layer's format, size, source
			 * and place on the panel, logged whenever that changes (by a signature of them), at most 120 times a boot.
			 */
			static unsigned undirectSaid;
			static uint64_t undirectLast;
			uint64_t sig = 1469598103934665603ULL;
			char line[640];
			size_t n = 0;

			for (unsigned layer = 0; layer < SWAP_LAYERS; layer++) {
				MiniIOSurface * t = surfaces[layer];
				const uint32_t words[] = { swapWord(swap, SWAP_SURFACE(layer)) != 0, t ? t->info.pixelFormat : 0, t ? t->info.width : 0,
					                   t ? t->info.height : 0, swapWord(swap, SWAP_SOURCE(layer) + 8), swapWord(swap, SWAP_DEST(layer)),
					                   swapWord(swap, SWAP_DEST(layer) + 4), swapWord(swap, SWAP_DEST(layer) + 8),
					                   swapWord(swap, SWAP_DEST(layer) + 12) };

				for (unsigned w = 0; w < sizeof(words) / sizeof(words[0]); w++) {
					sig = (sig ^ words[w]) * 1099511628211ULL;
				}
			}
			if (sig != undirectLast && undirectSaid < 120) {
				undirectLast = sig;
				IOLog("MiniIOMobileFramebuffer: dd: not direct #%u (swap %u, panel %ux%u, set 0x%x cleared 0x%x):\n", undirectSaid + 1,
				    swapWord(swap, SWAP_ID), fWidth, fHeight, set, swapWord(swap, SWAP_LAYERS_CLEARED));
				for (unsigned layer = 0; layer < SWAP_LAYERS && n + 120 < sizeof(line); layer++, n = 0) {
					uint32_t sid = swapWord(swap, SWAP_SURFACE(layer));
					MiniIOSurface * t = surfaces[layer];
					int32_t sr[4], ds[4];

					memcpy(sr, swap + SWAP_SOURCE(layer), sizeof(sr));
					memcpy(ds, swap + SWAP_DEST(layer), sizeof(ds));
					if (sid == 0) {
						continue;
					}
					n += (size_t) snprintf(line + n, sizeof(line) - n, " | L%u s%u %ux%u '%c%c%c%c' %u planes %u B/px, src %d,%d %dx%d -> "
					    "%d,%d %dx%d%s", layer, sid, t ? t->info.width : 0, t ? t->info.height : 0,
					    t ? (int) (t->info.pixelFormat >> 24 & 0xff) : '?', t ? (int) (t->info.pixelFormat >> 16 & 0xff) : '?',
					    t ? (int) (t->info.pixelFormat >> 8 & 0xff) : '?', t ? (int) (t->info.pixelFormat & 0xff) : '?',
					    t ? t->info.planeCount : 0, t ? t->info.bytesPerElement : 0, sr[0], sr[1], sr[2], sr[3], ds[0], ds[1], ds[2], ds[3],
					    t ? (t->client != NULL ? " app's" : " ours") : " MISSING");
					IOLog("MiniIOMobileFramebuffer: dd: not direct #%u%s\n", undirectSaid + 1, line);
				}
				undirectSaid++;
			}
		}
		if (!direct && fDirect != NULL) {
			/*
			 * (dd3) The pipes go back to the panel's memory only once this frame is drawn there (after copyBackBuffer below):
			 * switched first, the panel showed for a refresh what that memory held from before the direct frames -- a flicker
			 * at every fall-back (dd120: the swipe up from the lock screen, a frame of several layers).
			 */
			undirect = true;
			fSameValid = false;
		}
	}
	/* fb_yuv: the video layers first, under the rest (see gYUV) */
	for (unsigned layer = 0; !direct && gYUV != 0 && layer < SWAP_LAYERS; layer++) {
		MiniIOSurface * s = surfaces[layer];
		int32_t src[4], dst[4];

		if (s == NULL || s->info.planeCount != 2) {
			continue;
		}
		memcpy(src, swap + SWAP_SOURCE(layer), sizeof(src));
		memcpy(dst, swap + SWAP_DEST(layer), sizeof(dst));
		OSIncrementAtomic((volatile SInt32 *) &s->shownReading);
		if (drawYUV(s, src, dst)) {
			fOver = true;
			fStatVideo++;
			fStatVideoKept += (set & 1u << layer) == 0;
		}
		OSDecrementAtomic((volatile SInt32 *) &s->shownReading);
	}
	bool laid = false, laidCounted = false;          /* fb_over: a four-byte layer is drawn already; this frame counted */
	static bool laidSaid;
	for (unsigned layer = 0; !direct && layer < SWAP_LAYERS; layer++) {
		uint32_t sid = swapWord(swap, SWAP_SURFACE(layer));
		int32_t src[4], dst[4];
		MiniIOSurface * s;

		layers |= sid != 0 ? 1u << layer : 0;
		/* the frames' surfaces: is it a few, in turn? */
		for (unsigned i = 0; layer == 0 && sid != 0 && i < 8; i++) {
			if (fStatSurfaces[i] == 0 || fStatSurfaces[i] == sid) {
				fStatSurfaces[i] = sid;
				break;
			}
		}
		if (sid == 0) {
			/* the bottom layer taken away: nothing is shown, the screen is black */
			if (layer == 0 && (set & 1) && fGraphics && !fOver) {        /* (fb_yuv: not over the video drawn) */
				/*
				 * Plain aligned stores, not bzero: the panel's memory is device memory under the phone's
				 * hypervisor, and bzero's DC ZVA and unaligned stores fault there ("Unaligned kernel data
				 * abort" in IOMobileFramebuffer::show, the first time SpringBoard dropped the bottom layer).
				 */
				for (uint32_t y = 0; y < fPanelHeight; y++) {
					if (fBackBuffer != NULL) {
						bzero(fBackBuffer + (size_t) y * fRowBytes, (size_t) fPanelWidth * 4);
					} else {
						volatile uint64_t *row = (volatile uint64_t *) (fBase + (size_t) y * fRowBytes);
						for (uint32_t x = 0; x < fPanelWidth / 2; x++) {
							row[x] = 0;
						}
					}
				}
			}
			continue;
		}
		memcpy(src, swap + SWAP_SOURCE(layer), sizeof(src));
		memcpy(dst, swap + SWAP_DEST(layer), sizeof(dst));
		s = surfaces[layer];
		if (report) {
			printf("MiniIOMobileFramebuffer: swap %u layer %u: surface %u%s (%ux%u '%c%c%c%c') "
			    "from %d,%d %dx%d to %d,%d %dx%d, layers set 0x%x\n", swapWord(swap, SWAP_ID), layer, sid,
			    s ? "" : " MISSING", s ? s->info.width : 0, s ? s->info.height : 0,
			    s ? (int) (s->info.pixelFormat >> 24 & 0xff) : '?', s ? (int) (s->info.pixelFormat >> 16 & 0xff) : '?',
			    s ? (int) (s->info.pixelFormat >> 8 & 0xff) : '?', s ? (int) (s->info.pixelFormat & 0xff) : '?',
			    src[0], src[1], src[2], src[3], dst[0], dst[1], dst[2], dst[3], set);
		}
		if (s == NULL) {
			continue;
		}
		if ((report || fSwapsShown % 2000 == 0) && s->pixels() != NULL) {
			/*
			 * (popsicle 2026-12-07, direct display step 1) Whether the display could fetch this surface itself: its pixels'
			 * physical address, row pitch, and in how many physically contiguous runs its bytes lie (the display's source pipe
			 * takes one address and a stride, no page list unless an SMMU maps it).
			 */
			uint64_t length = (uint64_t) s->info.height * s->info.bytesPerRow, first = 0, previous = 0;
			uint32_t runs = 0, missing = 0;

			for (uint64_t at = 0; length != 0 && at < length; at += PAGE_SIZE) {
				addr64_t va = (addr64_t) (uintptr_t) (s->pixels() + at) & ~(addr64_t) PAGE_MASK;
				ppnum_t pn = pmap_find_phys(kernel_pmap, va);
				uint64_t pa = (uint64_t) pn << PAGE_SHIFT;

				if (pn == 0) {
					missing++;
					continue;
				}
				if (at == 0) {
					first = pa + ((uintptr_t) s->pixels() & PAGE_MASK);
				}
				runs += previous == 0 || pa != previous + PAGE_SIZE;
				previous = pa;
			}
			IOLog("MiniIOMobileFramebuffer: direct: swap %u layer %u, %ux%u '%c%c%c%c' from %d,%d %dx%d to %d,%d %dx%d: "
			    "surface %u at phys %#llx, %u bytes a row, %llu bytes in %u contiguous run%s "
			    "(%u pages unmapped), %s memory; panel at phys %#llx\n", swapWord(swap, SWAP_ID), layer, s->info.width,
			    s->info.height, (int) (s->info.pixelFormat >> 24 & 0xff), (int) (s->info.pixelFormat >> 16 & 0xff),
			    (int) (s->info.pixelFormat >> 8 & 0xff), (int) (s->info.pixelFormat & 0xff),
			    src[0], src[1], src[2], src[3], dst[0], dst[1], dst[2], dst[3], sid, first, s->info.bytesPerRow, length, runs,
			    runs == 1 ? "" : "s", missing, s->client != NULL ? "its maker's" : "our own", (unsigned long long) vinfo.v_physaddr);
		}
		if (s->info.bytesPerElement == 4 && s->info.planeCount == 0 && fOver) {
			/* fb_yuv: how much of this layer lets the video through, row by row, for the first swaps with one */
			static unsigned profiled;

			if (profiled < 3 && s->info.height != 0 &&
			    s->holds((uint64_t) (s->info.height - 1) * s->info.bytesPerRow, (uint64_t) s->info.width * 4)) {
				char line[512];
				size_t n = 0;
				const uint8_t * px = s->pixels();

				profiled++;
				for (uint32_t y = 0; px != NULL && y < s->info.height && n + 16 < sizeof(line); y += s->info.height >= 24 ? s->info.height / 24 : 1) {
					const uint32_t * row = (const uint32_t *) (px + (size_t) y * s->info.bytesPerRow);
					uint32_t clear = 0, solid = 0;

					for (uint32_t x = 0; x < s->info.width; x += 8) {
						uint32_t a = row[x] >> 24;
						clear += a == 0;
						solid += a == 255;
					}
					n += (size_t) snprintf(line + n, sizeof(line) - n, " %u:%u/%u", y, clear, solid);
				}
				IOLog("MiniIOMobileFramebuffer: fb_yuv: layer %u over the video (%ux%u), row: clear/opaque of every 8th pixel:%s\n",
				    layer, s->info.width, s->info.height, line);
			}
		}
		if (s->info.bytesPerElement == 4 && s->info.planeCount == 0) {
			if (!fGraphics) {
				/* the first picture: the kernel's text console must stop drawing over it */
				fGraphics = true;
				PE_initialize_console(NULL, kPEGraphicsMode);
				PE_initialize_console(NULL, kPEReleaseScreen);
			}
			OSIncrementAtomic((volatile SInt32 *) &s->shownReading);
			drawLayer(s, src, dst);
			OSDecrementAtomic((volatile SInt32 *) &s->shownReading);
			if (layer == 0) {
				recorded = s;   /* (recorded once the frame is in the panel's memory: see below) */
			}
			/* fb_over: the four-byte layers after this one in the swap are laid over it by their alpha (see gOverLayers) */
			if (gOverLayers != 0 && !laid) {
				laid = true;
			} else if (gOverLayers != 0 && laid && !laidCounted) {
				laidCounted = true;
				fStatLaid++;
				if (!laidSaid) {
					laidSaid = true;
					IOLog("MiniIOMobileFramebuffer: fb_over: swap %u: layer %u (surface %u, %ux%u) laid over the layer(s) "
					    "below by its alpha (fb_over=0: copied over them)\n", swapWord(swap, SWAP_ID), layer, sid,
					    s->info.width, s->info.height);
				}
			}
			if (laid) {
				fOver = true;
			}
		}
	}
	/* (fb_same: only a frame drawn by comparison leaves the panel as fSame says; any other, the next is compared with nothing) */
	fSameValid = fSameUsed;
	composed = mach_absolute_time();
	if (!direct) {
		copyBackBuffer();
	}
	if (undirect) {
		/* (dd3) the frame is in the panel's memory now: the pipes back on it, then the last direct frame let go */
		__asm__ volatile ("dsb sy" ::: "memory");
		hakios_dd_off();
		MiniIOSurfaceDrop(fDirect);
		fDirect = NULL;
	}
	if (fScanTarget != 0) {
		uint64_t up = usToAbs(500), down = usToAbs(100), floor = usToAbs(1000), ceiling = usToAbs(8000);

		fStatScanFrames++;
		if (fScanLate != 0) {
			fStatScanLate++;
			fScanCleanFrames = 0;
			fScanLead = fScanLead + up < ceiling ? fScanLead + up : ceiling;
		} else if (++fScanCleanFrames >= (hakios_display_scan_video() ? 10u : 60u)) {
			fScanCleanFrames = 0;
			fScanLead = fScanLead > floor + down ? fScanLead - down : floor;
		}
		scanObserve();
	}
	/*
	 * Only now is the frame in the panel's memory: the swap after it may be handed over. Given back any
	 * earlier, the window server would draw a frame more ahead of the panel than fb_queue says.
	 */
	IOLockLock(fSwapLock);
	fSwapFirst = (fSwapFirst + 1) % SWAP_QUEUE;
	fSwapsWaiting--;
	IOLockWakeup(fSwapLock, &fSwapsWaiting, true);
	IOLockUnlock(fSwapLock);
	drawn = mach_absolute_time();
	fStatCopying += drawn - composed;
	if (recorded != NULL) {
		record(recorded);
		mirrorOffer(recorded);          /* (12-09) the rear mirror */
	}
	fSwapsShown++;
	if (gTouchLat) {
		hakios_tl("tl: v %u ready %llu shown %llu done %llu composed %llu target %llu late %u lead %llu\n",
		    swapWord(swap, SWAP_ID), micros(ready), micros(shown), micros(drawn), micros(composed),
		    fScanTarget != 0 ? micros(fScanTarget) : 0, fScanLate, micros(fScanLead));
	}
	if (layers != fLayersShown) {
		printf("MiniIOMobileFramebuffer: swap #%u: surfaces in layers 0x%x now (0x%x before): %u %u %u %u\n", fSwapsShown, layers,
		    fLayersShown, swapWord(swap, SWAP_SURFACE(0)), swapWord(swap, SWAP_SURFACE(1)), swapWord(swap, SWAP_SURFACE(2)),
		    swapWord(swap, SWAP_SURFACE(3)));
		fLayersShown = layers;
	}

	/* every five seconds in which something was drawn: how many frames, and what each cost here */
	fStatFrames++;
	fStatDrawing += mach_absolute_time() - began;
	if (fStatSince == 0) {
		fStatSince = began;
	}
	absolutetime_to_nanoseconds(mach_absolute_time() - fStatSince, &nanos);
	if (nanos >= 5 * NSEC_PER_SEC) {
		uint64_t drawing, waiting, beat;
		unsigned different;

		absolutetime_to_nanoseconds(fStatDrawing, &drawing);
		absolutetime_to_nanoseconds(fStatWaiting, &waiting);
		absolutetime_to_nanoseconds(fStatBeatWait, &beat);
		IOLog("MiniIOMobileFramebuffer: %u frames in %llu ms (%llu a second), %llu us each in the driver, after %llu us "
		    "waiting for the GPU and, %u of them, %llu us for the next refresh; %u swaps waited for the frame before, "
		    "%u gave up; %u swaps came a refresh late themselves\n", fStatFrames, nanos / NSEC_PER_MSEC,
		    fStatFrames * NSEC_PER_SEC / nanos, drawing / fStatFrames / NSEC_PER_USEC,
		    waiting / fStatFrames / NSEC_PER_USEC, fStatOnBeat, fStatOnBeat ? beat / fStatOnBeat / NSEC_PER_USEC : 0,
		    fStatHeld, fStatLost, fStatSwapsLate);
		IOLog("MiniIOMobileFramebuffer: %u swaps came before the GPU work of their surface, %u of them shown without it; "
		    "%u read by the display itself (fb_direct)\n", fStatStale, fStatStaleShown, fStatDirect);
		fStatDirect = 0;
		{
			/*
			 * (popsicle, 2026-11-25) is it slow for want of a clock, or of a turn on its core? 20000 dependent additions, one a
			 * cycle, with interrupts off: the megahertz of the core the presenter is on (10 us at 2 GHz)
			 */
			uint64_t copying, t0, t1, x = 1, n = 2000, ns;
			boolean_t enabled = ml_set_interrupts_enabled(FALSE);

			t0 = mach_absolute_time();
			__asm__ volatile("1:\n\tadd %0, %0, %0\n\tadd %0, %0, %0\n\tadd %0, %0, %0\n\tadd %0, %0, %0\n\tadd %0, %0, %0\n\t"
			    "add %0, %0, %0\n\tadd %0, %0, %0\n\tadd %0, %0, %0\n\tadd %0, %0, %0\n\tadd %0, %0, %0\n\tsubs %1, %1, #1\n\tb.ne 1b"
			    : "+r" (x), "+r" (n) : : "cc");
			t1 = mach_absolute_time();
			(void) ml_set_interrupts_enabled(enabled);
			absolutetime_to_nanoseconds(t1 - t0, &ns);
			absolutetime_to_nanoseconds(fStatCopying, &copying);
			fStatCopying = 0;
			IOLog("MiniIOMobileFramebuffer: of those us %llu copying to the panel; this core at %llu MHz, neon %d\n",
			    copying / fStatFrames / NSEC_PER_USEC, ns != 0 ? 20000ull * 1000 / ns : 0ull, fGroups != NULL);
		}
		if (fStatSameFrames != 0) {
			/*
			 * (fb_same) frames compared/all, of them unchanged; stripes of the panel not drawn/of those frames; the rows of the
			 * picture that changed, lowest and highest (in blocks of SAME_ROWS; -1: none). One line: hakios_tl() keeps 191 bytes.
			 */
			IOLog("MiniIOMobileFramebuffer: fb_same: %u/%u frames compared, %u unchanged; %u/%u stripes not drawn; changed rows %d-%d\n",
			    fStatSameFrames, fStatFrames, fStatSameWhole,
			    fStatSameSkipped, fStatSameStripes, fStatSameLow == UINT32_MAX ? -1 : (int) (fStatSameLow * SAME_ROWS),
			    fStatSameLow == UINT32_MAX ? -1 : (int) (fStatSameHigh * SAME_ROWS + SAME_ROWS - 1));
		}
		fStatSameFrames = fStatSameWhole = fStatSameStripes = fStatSameSkipped = fStatSameHigh = 0;
		fStatSameLow = UINT32_MAX;
		if (surfaces[0] != NULL) {
			IOLog("MiniIOMobileFramebuffer: the last swap's surface %u: its last GPU submission %u (0: none ever named it)\n",
			    surfaces[0]->sid, surfaces[0]->drawn);
		}
		if (fStatVideo != 0) {
			IOLog("MiniIOMobileFramebuffer: fb_yuv: a video layer in %u of these frames, in %u of them kept from the swap before\n",
			    fStatVideo, fStatVideoKept);
			fStatVideo = fStatVideoKept = 0;
		}
		if (fStatLaid != 0) {
			IOLog("MiniIOMobileFramebuffer: fb_over: a layer laid over another in %u of these frames\n", fStatLaid);
			fStatLaid = 0;
		}
		fStatSwapsLate = fStatStale = fStatStaleShown = 0;
		/*
		 * The last swap as it came, every five seconds rather than for the first eight: the
		 * first ones are lost from a long run's log, and with CoreAnimation's GPU renderer the
		 * panel stayed on the loader's picture through hundreds of swaps that each cost 0 us
		 * here -- swaps with no surface in them, or with one not found. The words of the header
		 * that are not zero, offset:value, for what the window server put where.
		 */
		{
			char words[400];
			unsigned at = 0;

			for (unsigned off = 0; off < 0x110 && at < sizeof(words) - 24; off += 4) {
				uint32_t w = swapWord(swap, off);

				if (w != 0) {
					at += (unsigned) snprintf(words + at, sizeof(words) - at, " %x:%x", off, w);
				}
			}
			words[at] = '\0';
			IOLog("MiniIOMobileFramebuffer: the last swap: surfaces %u %u %u %u (found %d %d %d %d); words%s\n",
			    swapWord(swap, SWAP_SURFACE(0)), swapWord(swap, SWAP_SURFACE(1)), swapWord(swap, SWAP_SURFACE(2)),
			    swapWord(swap, SWAP_SURFACE(3)), surfaces[0] != NULL, surfaces[1] != NULL, surfaces[2] != NULL,
			    surfaces[3] != NULL, words);
		}
		for (different = 0; different < 8 && fStatSurfaces[different] != 0; different++) {
		}
		if (different == 8 && fStatFrames > 8) {
			uint32_t made, freed, again;
			uint64_t making, freeing;

			/* (CoreAnimation has made itself a new surface for every frame: see "the frames' surfaces" above) */
			MiniIOSurfaceCost(&made, &making, &freed, &freeing, &again);
			IOLog("MiniIOMobileFramebuffer: the frames came in surfaces %u, %u, %u, %u, %u and on, none twice; in that time "
			    "%u surfaces of all kinds were made, in %llu us each (%u of them of memory kept from one before), and %u "
			    "freed, in %llu us each\n", fStatSurfaces[0], fStatSurfaces[1], fStatSurfaces[2], fStatSurfaces[3],
			    fStatSurfaces[4], made, making, again, freed, freeing);
		}
		bzero(fStatSurfaces, sizeof(fStatSurfaces));
		fStatHeld = fStatLost = fStatOnBeat = 0;
		fStatWaiting = fStatBeatWait = 0;
		reportFrameTimes();
		if (fDiff) {
			IOLog("MiniIOMobileFramebuffer: %llu pixels of the panel changed a frame, all within %u,%u to %u,%u\n",
			    fDiffPixels / fStatFrames, fDiffLeft, fDiffTop, fDiffRight, fDiffBottom);
			fDiffPixels = 0;
			fDiffLeft = fDiffTop = ~0u;
			fDiffRight = fDiffBottom = 0;
		}
		fStatFrames = 0;
		fStatDrawing = 0;
		fStatSince = 0;
	}
	IOLockUnlock(fLock);
}

/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * */

class IOMobileFramebufferUserClient : public IOUserClient
{
	OSDeclareDefaultStructors(IOMobileFramebufferUserClient);

	task_t                  fTask;
	IOMobileFramebuffer *   fOwner;
	IOLock *                fLock;
	mach_port_t             fPorts[kFBNotifyTypes];
	mach_vm_address_t       fCallbacks[kFBNotifyTypes];
	io_user_reference_t     fRefcons[kFBNotifyTypes];
	thread_call_t           fVSyncCall;
	uint64_t                fVSyncCount;
	uint64_t                fVSyncTime;             /* when the refresh being waited for is due */
	bool                    fVSyncRunning;
	bool                    fClosed;

	static void vsyncFired(thread_call_param_t self, thread_call_param_t unused);
	void vsync(void);
	void armVSync(void);

public:
	virtual bool initWithTask(task_t owningTask, void * securityID, UInt32 type, OSDictionary * properties) APPLE_KEXT_OVERRIDE;
	virtual bool start(IOService * provider) APPLE_KEXT_OVERRIDE;
	virtual IOReturn clientClose(void) APPLE_KEXT_OVERRIDE;
	virtual void free(void) APPLE_KEXT_OVERRIDE;
	virtual IOReturn registerNotificationPort(mach_port_t port, UInt32 type, io_user_reference_t refCon) APPLE_KEXT_OVERRIDE;
	virtual IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments * args,
	    IOExternalMethodDispatch * dispatch, OSObject * target, void * reference) APPLE_KEXT_OVERRIDE;
private:
	IOReturn method(uint32_t selector, IOExternalMethodArguments * args);
};

OSDefineMetaClassAndStructors(IOMobileFramebufferUserClient, IOUserClient);

bool
IOMobileFramebufferUserClient::initWithTask(task_t owningTask, void * securityID, UInt32 type, OSDictionary * properties)
{
	if (!IOUserClient::initWithTask(owningTask, securityID, type, properties)) {
		return false;
	}
	/*
	 * (held, not only named: the send rights it makes go into this task's space. A program that hands its connection to
	 * another and exits is gone before the connection is, and the other's calls must not find a task that has been freed)
	 */
	fTask = owningTask;
	task_reference(fTask);
	{
		char procname[32] = "?";
		proc_selfname(procname, sizeof(procname));
		IOLog("MiniIOMobileFramebuffer: opened by %s[%d], type %u\n", procname, proc_selfpid(), (unsigned) type);
	}
	return true;
}

bool
IOMobileFramebufferUserClient::start(IOService * provider)
{
	fOwner = OSDynamicCast(IOMobileFramebuffer, provider);
	if (fOwner == NULL || !IOUserClient::start(provider)) {
		return false;
	}
	fLock = IOLockAlloc();
	fVSyncCall = thread_call_allocate(&IOMobileFramebufferUserClient::vsyncFired, this);
	return fLock != NULL && fVSyncCall != NULL;
}

IOReturn
IOMobileFramebufferUserClient::clientClose(void)
{
	if (fLock != NULL) {
		IOLockLock(fLock);
		fClosed = true;
		IOLockUnlock(fLock);
	}
	if (fVSyncCall != NULL) {
		thread_call_cancel_wait(fVSyncCall);
	}
	if (!isInactive()) {
		terminate();
	}
	return kIOReturnSuccess;
}

void
IOMobileFramebufferUserClient::free(void)
{
	if (fVSyncCall != NULL) {
		thread_call_cancel_wait(fVSyncCall);
		thread_call_free(fVSyncCall);
		fVSyncCall = NULL;
	}
	for (unsigned i = 0; i < kFBNotifyTypes; i++) {
		if (fPorts[i] != NULL) {
			releaseNotificationPort(fPorts[i]);
			fPorts[i] = NULL;
		}
	}
	if (fLock != NULL) {
		IOLockFree(fLock);
		fLock = NULL;
	}
	if (fTask != NULL) {
		task_deallocate(fTask);
		fTask = NULL;
	}
	IOUserClient::free();
}

IOReturn
IOMobileFramebufferUserClient::registerNotificationPort(mach_port_t port, UInt32 type, io_user_reference_t refCon)
{
	mach_port_t old;

	IOLog("MiniIOMobileFramebuffer: notification port for type %u\n", (unsigned) type);
	if (type >= kFBNotifyTypes) {
		return kIOReturnBadArgument;
	}
	IOLockLock(fLock);
	old = fPorts[type];
	fPorts[type] = port;
	if (type == kFBNotifyVSync && port != NULL && fCallbacks[type] != 0 && !fVSyncRunning && !fClosed) {
		/* (the refreshes asked for before there was a port to send them to stopped at the first: started again) */
		fVSyncRunning = true;
		armVSync();
	}
	IOLockUnlock(fLock);
	if (old != NULL) {
		releaseNotificationPort(old);
	}
	return kIOReturnSuccess;
}

void
IOMobileFramebufferUserClient::vsyncFired(thread_call_param_t self, thread_call_param_t unused)
{
	((IOMobileFramebufferUserClient *) self)->vsync();
}

/* With the lock held. */
void
IOMobileFramebufferUserClient::armVSync(void)
{
	uint64_t period, now = mach_absolute_time();

	/* one refresh after the last, not after whenever we got round to this: the rate does not drift */
	if (gPanel.ok) {
		/*
		 * The panel's own refresh: the next of its readouts to begin, at least half a refresh after
		 * the one told last (none twice, and none left out for a timer that ran late)
		 */
		scanObserve();
		period = gPanel.period;
		if (gPanel.ok) {
			uint64_t next = scanNextStart(now + usToAbs(500));

			if (fVSyncTime != 0 && next < fVSyncTime + period / 2) {
				next += period;
			}
			fVSyncTime = next;
			thread_call_enter_delayed(fVSyncCall, fVSyncTime);
			return;
		}
	}
	nanoseconds_to_absolutetime(NSEC_PER_SEC / refreshHz(), &period);
	fVSyncTime += period;
	if (fVSyncTime <= now || fVSyncTime > now + 2 * period) {
		fVSyncTime = now + period;
	}
	thread_call_enter_delayed(fVSyncCall, fVSyncTime);
}

/*
 * One refresh: tell the client, which gets three 64-bit numbers as six 32-bit halves --
 * the time of this refresh, the same again (the time it was presented), and a counter.
 */
void
IOMobileFramebufferUserClient::vsync(void)
{
	OSAsyncReference64 ref;
	io_user_reference_t args[6];
	uint64_t now;
	bool send = false;

	IOLockLock(fLock);
	now = fVSyncTime;
	if (fClosed || fCallbacks[kFBNotifyVSync] == 0 || fPorts[kFBNotifyVSync] == NULL) {
		fVSyncRunning = false;
	} else {
		fVSyncCount++;
		setAsyncReference64(ref, fPorts[kFBNotifyVSync], fCallbacks[kFBNotifyVSync], fRefcons[kFBNotifyVSync], fTask);
		args[0] = (uint32_t) now;
		args[1] = now >> 32;
		args[2] = (uint32_t) now;
		args[3] = now >> 32;
		args[4] = (uint32_t) fVSyncCount;
		args[5] = fVSyncCount >> 32;
		send = true;
		armVSync();
		/*
		 * sent with the lock held: registerNotificationPort() swaps the port under it and lets the old one go after, and
		 * a send after the lock was let go could be to a port freed meanwhile. (The send drops rather than waits: it does
		 * not hold the lock for long.)
		 */
		sendAsyncResult64WithOptions(ref, kIOReturnSuccess, args, 6, kIOUserNotifyOptionCanDrop);
	}
	IOLockUnlock(fLock);
	if (send) {
		uint64_t late;

		absolutetime_to_nanoseconds(mach_absolute_time() - now, &late);
		if (gTouchLat && late > NSEC_PER_MSEC) {
			/* tl: y COUNT due DUE late US: a refresh told to the window server over a millisecond late */
			hakios_tl("tl: y %llu due %llu late %llu\n", fVSyncCount, micros(now), late / NSEC_PER_USEC);
		}
	} else if (gTouchLat) {
		hakios_tl("tl: Y off at %llu\n", micros(mach_absolute_time()));
	}
}

/*
 * A call made asynchronously hands over a send right to its wake port, which is the driver's once the call succeeds
 * (MIG takes it back only on an error). None of these calls keeps it -- the answers go to the notification ports -- so it
 * is given back here, or every such call would leave a port behind for good.
 */
IOReturn
IOMobileFramebufferUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments * args,
    IOExternalMethodDispatch * dispatch, OSObject * target, void * reference)
{
	IOReturn result;

	/*
	 * (closed: its program is gone, or let go of it. Whoever else has the connection still -- it was handed on -- is not
	 * served in its place: the answers would be made in the space of the task that opened it)
	 */
	IOLockLock(fLock);
	result = fClosed ? kIOReturnNotOpen : kIOReturnSuccess;
	IOLockUnlock(fLock);
	if (result == kIOReturnSuccess) {
		result = method(selector, args);
	}

	(void) dispatch;
	(void) target;
	(void) reference;
	if (result == kIOReturnSuccess && args->asyncWakePort != MACH_PORT_NULL) {
		releaseAsyncReference64(args->asyncReference);
	}
	return result;
}

IOReturn
IOMobileFramebufferUserClient::method(uint32_t selector, IOExternalMethodArguments * args)
{
	const uint64_t * in = args->scalarInput;
	uint64_t * out = args->scalarOutput;
	MiniIOSurface * s;

	if (selector < 128 && gFBCalls[selector] < gFBTrace) {
		char procname[32] = "?";

		gFBCalls[selector]++;
		proc_selfname(procname, sizeof(procname));
		/* printf and not IOLog: both reach the kernel's log, which the loader brings back from the
		 * phone, and only printf reaches a serial console -- QEMU's, where these lines are how one
		 * sees whether the window server swaps at all */
		printf("MiniIOMobileFramebuffer: %s[%d] selector %u (scalars %u in [0x%llx 0x%llx 0x%llx 0x%llx], %u out; "
		    "structure %u in, %u out)\n", procname, proc_selfpid(), selector, args->scalarInputCount,
		    args->scalarInputCount > 0 ? in[0] : 0, args->scalarInputCount > 1 ? in[1] : 0,
		    args->scalarInputCount > 2 ? in[2] : 0, args->scalarInputCount > 3 ? in[3] : 0, args->scalarOutputCount,
		    args->structureInputSize, args->structureOutputSize);
	}

	switch (selector) {
	case kFBMethodGetDisplaySize:                   /* out: width, height */
		if (args->scalarOutputCount < 2) {
			return kIOReturnBadArgument;
		}
		out[0] = fOwner->fWidth;
		out[1] = fOwner->fHeight;
		args->scalarOutputCount = 2;
		return kIOReturnSuccess;

	case kFBMethodGetID:
		if (args->scalarOutputCount < 1) {
			return kIOReturnBadArgument;
		}
		out[0] = 1;
		args->scalarOutputCount = 1;
		return kIOReturnSuccess;

	case kFBMethodGetDotPitch:                      /* out: pixels per inch */
		if (args->scalarOutputCount < 1) {
			return kIOReturnBadArgument;
		}
		out[0] = kFBDotsPerInch * fOwner->fWidth / kFBDefaultWidth;
		args->scalarOutputCount = 1;
		return kIOReturnSuccess;

	case kFBMethodGetLayerDefaultSurface:           /* in: size wanted (or 0, 0); out: a send right for the surface */
		if (args->scalarOutputCount < 1) {
			return kIOReturnBadArgument;
		}
		s = fOwner->defaultSurface();
		if (s == NULL) {
			return kIOReturnNoMemory;
		}
		out[0] = MiniIOSurfaceMakeSendRight(fTask, s);
		args->scalarOutputCount = 1;
		return out[0] != 0 ? kIOReturnSuccess : kIOReturnNoMemory;

	case kFBMethodSwapBegin:                        /* out: the number of the new swap */
		if (args->scalarOutputCount < 1) {
			return kIOReturnBadArgument;
		}
		out[0] = OSIncrementAtomic(&fOwner->fSwapID) + 1;
		args->scalarOutputCount = 1;
		return kIOReturnSuccess;

	case kFBMethodSwapEnd:
		if (args->structureInput == NULL || args->structureInputSize < SWAP_SIZE) {
			IOLog("MiniIOMobileFramebuffer: swap request of %u bytes, expected %u\n", args->structureInputSize, SWAP_SIZE);
			return kIOReturnBadArgument;
		}
		if (args->structureInputSize >= SWAP26_SIZE) {
			/*
			 * Darwin 26's request (0x588 bytes) is Darwin 16.5's with 0x48 bytes more ahead of the swap's own
			 * fields: the ID, the layers' surfaces, source rectangles, flags, destination rectangles and the
			 * masks of the layers set and cleared all sit 0x48 further on (kern_SwapBegin/SwapSetLayer in
			 * IOMobileFramebuffer.framework). Seen from there it is the old one.
			 */
			uint8_t old[SWAP_SIZE];

			memcpy(old, (const uint8_t *) args->structureInput + SWAP26_SHIFT, SWAP_SIZE);
			fOwner->present(old);
			return kIOReturnSuccess;
		}
		fOwner->present((const uint8_t *) args->structureInput);
		return kIOReturnSuccess;

	case kFBMethodSwapWait:                         /* a swap is on the screen as soon as it is made */
		if (gTouchLat) {
			hakios_tl("tl: w %llu %#llx %#llx at %llu\n", args->scalarInputCount > 0 ? in[0] : 0,
			    args->scalarInputCount > 1 ? in[1] : 0, args->scalarInputCount > 2 ? in[2] : 0, micros(mach_absolute_time()));
		}
		return kIOReturnSuccess;
	case kFBMethodSwapSignal:
	case kFBMethodSwapCancel:
	case kFBMethodSwapCancelAll:
	case kFBMethodRequestPowerChange:
	case kFBMethodChangeFrameInfo:
		return kIOReturnSuccess;

	case kFBMethodNotifications:                    /* in: callback (0 = off), its argument, type, 0 */
		if (args->scalarInputCount < 3 || in[2] >= kFBNotifyTypes) {
			return kIOReturnBadArgument;
		}
		IOLockLock(fLock);
		fCallbacks[in[2]] = in[0];
		fRefcons[in[2]] = in[1];
		if (in[2] == kFBNotifyVSync && gTouchLat) {
			hakios_tl("tl: Y %s at %llu\n", in[0] != 0 ? (fVSyncRunning ? "on-running" : "on") : "asked-off",
			    micros(mach_absolute_time()));
		}
		if (in[2] == kFBNotifyVSync && in[0] != 0 && !fVSyncRunning && !fClosed) {
			fVSyncRunning = true;
			armVSync();
		}
		IOLockUnlock(fLock);
		return kIOReturnSuccess;

	case kFBMethodSupportedFrameInfo:               /* in: type; out: how many, and their tags: none */
		if (args->scalarOutputCount >= 1) {
			out[0] = 0;
			args->scalarOutputCount = 1;
		}
		if (args->structureOutput != NULL) {
			bzero(args->structureOutput, args->structureOutputSize);
		}
		return kIOReturnSuccess;

	case kFBMethodGetBlock:                         /* in: which block; out: its bytes */
		if (args->structureOutput == NULL) {
			return kIOReturnBadArgument;
		}
		bzero(args->structureOutput, args->structureOutputSize);
		if (args->scalarInputCount >= 1 && in[0] == 0x40 && args->structureOutputSize >= 12) {
			/* the current mode: its colour and timing identifiers */
			uint32_t ids[2] = { kFBColorID, kFBTimingID };

			memcpy((uint8_t *) args->structureOutput + 4, ids, sizeof(ids));
		}
		return kIOReturnSuccess;

	case kFBMethodGetCurrentAbsoluteTime:
		if (args->scalarOutputCount < 1) {
			return kIOReturnBadArgument;
		}
		out[0] = mach_absolute_time();
		args->scalarOutputCount = 1;
		return kIOReturnSuccess;

	default:
		break;
	}

	if (selector < 128 && !(gFBLogged[selector / 64] & (1ULL << (selector % 64)))) {
		gFBLogged[selector / 64] |= 1ULL << (selector % 64);
		IOLog("MiniIOMobileFramebuffer: selector %u not implemented (scalars %u in [0x%llx 0x%llx 0x%llx], %u out; "
		    "structure %u in, %u out)\n", selector, args->scalarInputCount, args->scalarInputCount > 0 ? in[0] : 0,
		    args->scalarInputCount > 1 ? in[1] : 0, args->scalarInputCount > 2 ? in[2] : 0, args->scalarOutputCount,
		    args->structureInputSize, args->structureOutputSize);
	}
	/* a request that only sets something is accepted; one that wants an answer gets zeros */
	if (args->scalarOutputCount != 0) {
		bzero(out, args->scalarOutputCount * sizeof(out[0]));
	}
	if (args->structureOutput != NULL && args->structureOutputSize != 0) {
		bzero(args->structureOutput, args->structureOutputSize);
	}
	return kIOReturnSuccess;
}

/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * */

/*
 * IOMobileFramebuffer.framework counts the displays it should wait for by looking for
 * children of /arm-io in the device tree whose device_type is "display-subsystem".
 */
static void
publishDisplayNode(void)
{
	IORegistryEntry * armio = IORegistryEntry::fromPath("/arm-io", gIODTPlane);
	IORegistryEntry * node;
	OSDictionary * props;
	OSData * data;

	if (armio == NULL) {
		IOLog("MiniIOMobileFramebuffer: no /arm-io in the device tree\n");
		return;
	}
	node = OSTypeAlloc(IORegistryEntry);
	props = OSDictionary::withCapacity(4);
	if (node != NULL && props != NULL) {
		data = OSData::withBytes("display-subsystem", sizeof("display-subsystem"));
		props->setObject("device_type", data);
		OSSafeReleaseNULL(data);
		data = OSData::withBytes("hakios,framebuffer", sizeof("hakios,framebuffer"));
		props->setObject("compatible", data);
		OSSafeReleaseNULL(data);
		data = OSData::withBytes("disp0", sizeof("disp0"));
		props->setObject("name", data);
		OSSafeReleaseNULL(data);
		if (node->init(props)) {
			node->setName("disp0");
			node->attachToParent(armio, gIODTPlane);
		}
	}
	OSSafeReleaseNULL(props);
	OSSafeReleaseNULL(node);
	armio->release();
}

/*
 * The graphics accelerator. There is none, but CoreAnimation waits half a minute for a
 * service of this class to appear before it looks for a GPU at all (once per process). An
 * accelerator without the properties that name its Metal and OpenGL ES drivers is passed
 * over by both, which leaves CoreAnimation with its software renderer, as before.
 *
 * With boot-arg metal=1 the service names our Metal plug-in from the start: MetalPluginName
 * "HakiosMetal", MetalPluginClassName "HakiosMetalDevice" (components/metal/plugin/plugin/HakiosMetalCA.m, installed as
 * /System/Library/Extensions/HakiosMetal.bundle), and a program that asks Metal for a device gets
 * ours -- CoreAnimation in backboardd among them, which then draws the screen with the GPU. A user
 * process may also remove the two, or put them back as they were (setProperties below): removing
 * them is the way back to the software renderer without a reboot. Without metal=1 (the default)
 * nothing changes: CoreAnimation keeps its software renderer, as in the RAM-only release. See
 * Documentation/metal-glass.md.
 */

/* Metal's step 2 reads exactly these two, in this order, off this service (docs/metal.md 1). */
#define kAcceleratorPluginNameKey      "MetalPluginName"
#define kAcceleratorPluginClassNameKey "MetalPluginClassName"
/* ... and the only values they take here: our plug-in's (components/metal/plugin) */
#define kAcceleratorPluginName         "HakiosMetal"
#define kAcceleratorPluginClassName    "HakiosMetalDevice"

static bool gAcceleratorTakesProperties;        /* boot-arg metal=1 */

class IOAcceleratorES : public IOService
{
	OSDeclareDefaultStructors(IOAcceleratorES);

public:
	virtual IOReturn setProperties(OSObject * properties) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(IOAcceleratorES, IOService);

/*
 * Switch Metal's own device discovery on, from user space: IORegistryEntrySetCFProperties() with
 * MetalPluginName and MetalPluginClassName. Metal reads the first (getMetalPluginClassForService,
 * 0x181a39ba4), builds "/System/Library/Extensions/" + it + ".bundle", opens that with NSBundle
 * and takes the class the second names; with the first missing it returns nil before it even
 * reads the second, and that single `cbz` is where the chain breaks on this port today.
 *
 * This method is the only thing that was in the way. IORegistryEntry::setProperties is
 * "return kIOReturnUnsupported" (IORegistryEntry.cpp) and IOService does not override it; the
 * MAC check in front of the call has no policy to ask, because this kernel registers no iokit
 * hook (bsd/kern/kern_minimac.c); and this service carries no property whitelist.
 *
 * Why it is gated on a boot-arg, which is a measured risk and not caution in general
 * (docs/metal.md 10.14): the conditions Metal puts on a device object are asserts, not soft
 * refusals (10.2-10.3). A process that asks Metal and is handed a half-made device does not
 * degrade to another renderer -- it aborts ("Assertion failed: ([self
 * conformsToProtocol:@protocol(MTLDeviceSPI)])", "failed assertion _limits.maxColorAttachments
 * > 0"), and an aborting daemon is restarted by launchd, which is a loop. Published instead at
 * registerService() time, the properties would exist before launchd, backboardd and SpringBoard
 * are born, so each of the three would take the Metal road on its first call, with nobody left
 * to read the log. Behind a boot-arg, a machine that has them is a machine booted on purpose to
 * have them, and the first such boot is meant to be RC=rc.darwin, where launchd is never born.
 *
 * An empty string removes a property rather than setting it. That is the way out of the loop
 * above without a reboot: the properties live only in the registry, so processes started after
 * they are gone go back to the software road.
 *
 * Everything else is refused, and refused whole, before anything is set: every process on the
 * machine can reach this method and the only thing it exists for is this one switch. That goes for
 * the values too: each property is either our plug-in's own name (kAcceleratorPluginName,
 * kAcceleratorPluginClassName) or empty. Metal makes a path of the first, so any other string
 * -- "../../../tmp/x", say -- would have every process that asks Metal for a device afterwards
 * load a bundle of the sender's choosing; compared whole with our name, no "/" or ".." gets by.
 */
IOReturn
IOAcceleratorES::setProperties(OSObject * properties)
{
	OSDictionary * dict = OSDynamicCast(OSDictionary, properties);
	OSCollectionIterator * keys;
	OSObject * next;
	char who[32] = "?";

	if (!gAcceleratorTakesProperties) {
		static unsigned said;

		if (said++ < 4) {
			proc_selfname(who, sizeof(who));
			IOLog("IOAcceleratorES: %s asks to set properties on it; boot-arg metal=1 was not given\n", who);
		}
		return kIOReturnUnsupported;
	}
	if (dict == NULL || dict->getCount() == 0) {
		return kIOReturnBadArgument;
	}
	keys = OSCollectionIterator::withCollection(dict);
	if (keys == NULL) {
		return kIOReturnNoMemory;
	}
	proc_selfname(who, sizeof(who));
	while ((next = keys->getNextObject()) != NULL) {
		const OSSymbol * key = OSDynamicCast(OSSymbol, next);

		if (key == NULL || (!key->isEqualTo(kAcceleratorPluginNameKey) &&
		    !key->isEqualTo(kAcceleratorPluginClassNameKey))) {
			IOLog("IOAcceleratorES: refusing what %s sent: only " kAcceleratorPluginNameKey " and "
			    kAcceleratorPluginClassNameKey " are taken here\n", who);
			keys->release();
			return kIOReturnUnsupported;
		}
		OSString * value = OSDynamicCast(OSString, dict->getObject(key));

		if (value == NULL) {
			IOLog("IOAcceleratorES: refusing \"%s\" from %s: Metal reads it as a CFString\n",
			    key->getCStringNoCopy(), who);
			keys->release();
			return kIOReturnBadArgument;
		}
		if (value->getLength() != 0 && !value->isEqualTo(key->isEqualTo(kAcceleratorPluginNameKey) ?
		    kAcceleratorPluginName : kAcceleratorPluginClassName)) {
			IOLog("IOAcceleratorES: refusing %s from %s: it is \"%s\" or nothing\n", key->getCStringNoCopy(), who,
			    key->isEqualTo(kAcceleratorPluginNameKey) ? kAcceleratorPluginName : kAcceleratorPluginClassName);
			keys->release();
			return kIOReturnBadArgument;
		}
	}
	keys->reset();
	while ((next = keys->getNextObject()) != NULL) {
		const OSSymbol * key = OSDynamicCast(OSSymbol, next);
		OSString * value = OSDynamicCast(OSString, dict->getObject(key));

		if (value->getLength() == 0) {
			removeProperty(key);
			IOLog("IOAcceleratorES: %s removed by %s\n", key->getCStringNoCopy(), who);
		} else if (setProperty(key, value)) {
			IOLog("IOAcceleratorES: %s = %s, set by %s\n", key->getCStringNoCopy(),
			    value->getCStringNoCopy(), who);
		} else {
			IOLog("IOAcceleratorES: %s could not be set\n", key->getCStringNoCopy());
			keys->release();
			return kIOReturnNoMemory;
		}
	}
	keys->release();
	return kIOReturnSuccess;
}

static void
publishAccelerator(IOService * provider)
{
	IOAcceleratorES * accelerator = OSTypeAlloc(IOAcceleratorES);
	uint32_t metal = 0;

	gAcceleratorTakesProperties = PE_parse_boot_argn("metal", &metal, sizeof(metal)) && metal != 0;
	if (accelerator != NULL && accelerator->init() && accelerator->attach(provider)) {
		accelerator->setName("sgx");
		/* (before registerService: whoever finds the service finds it with them) */
		if (gAcceleratorTakesProperties) {
			accelerator->setProperty(kAcceleratorPluginNameKey, kAcceleratorPluginName);
			accelerator->setProperty(kAcceleratorPluginClassNameKey, kAcceleratorPluginClassName);
			/* the first line to look for in the log of such a boot */
			IOLog("IOAcceleratorES: metal=%u: Metal's plug-in is HakiosMetal (HakiosMetalDevice); user space may "
			    "remove or restore " kAcceleratorPluginNameKey " and " kAcceleratorPluginClassNameKey "\n", metal);
		}
		accelerator->registerService();
	}
	OSSafeReleaseNULL(accelerator);
}

/*
 * A picture from inside the kernel (the GPU driver's first ones): rows of 32-bit pixels, put at
 * the top left corner of the panel as they are and cut to its size.
 */
extern "C" void
MiniIOMobileFramebufferShow(const uint8_t * pixels, uint32_t width, uint32_t height, uint32_t rowBytes)
{
	static bool graphics = false;
	uint32_t columns = width < vinfo.v_width ? width : (uint32_t) vinfo.v_width;
	uint32_t rows = height < vinfo.v_height ? height : (uint32_t) vinfo.v_height;

	if (vinfo.v_baseaddr == 0 || vinfo.v_depth != 32) {
		return;
	}
	if (!graphics) {
		/* Direct GPU presentation bypasses drawLayer's console handover. */
		graphics = true;
		PE_initialize_console(NULL, kPEGraphicsMode);
		PE_initialize_console(NULL, kPEReleaseScreen);
	}
	for (uint32_t y = 0; y < rows; y++) {
		memcpy((void *) (vinfo.v_baseaddr + (size_t) y * vinfo.v_rowbytes), pixels + (size_t) y * rowBytes,
		    (size_t) columns * 4);
	}
}

/* The panel's size in pixels, as MiniIOMobileFramebufferShow() cuts to it (0 x 0: there is no framebuffer to show on). */
extern "C" void
MiniIOMobileFramebufferPanel(uint32_t * width, uint32_t * height)
{
	bool usable = vinfo.v_baseaddr != 0 && vinfo.v_depth == 32;

	*width = usable ? (uint32_t) vinfo.v_width : 0;
	*height = usable ? (uint32_t) vinfo.v_height : 0;
}

/*
 * (popsicle, 2026-11-23, from our iOS 16.5 MiniIOMobileFramebuffer.cpp) AppleARMBacklight: the service iOS's CoreBrightness looks
 * for. Without one it takes the display for one whose light cannot be set: Control Center's slider greyed, Settings' doing
 * nothing. Its IODisplayParameters give the range (0 to 65536); what iOS sets comes to setProperties() and goes to the kernel's
 * backlight (bsd/dev/board/backlight.c, hakios_backlight_from_ios). Published with boot-arg backlight=2 (the panel's own light).
 */
extern "C" void hakios_backlight_from_ios(uint32_t level65536);

class AppleARMBacklight : public IOService
{
	OSDeclareDefaultStructors(AppleARMBacklight);
public:
	virtual IOReturn setProperties(OSObject * properties) APPLE_KEXT_OVERRIDE;
	void publish(uint32_t value);
};

OSDefineMetaClassAndStructors(AppleARMBacklight, IOService);

static uint32_t gBacklightCalls;

void
AppleARMBacklight::publish(uint32_t value)
{
	OSDictionary * parameters = OSDictionary::withCapacity(1), * brightness = OSDictionary::withCapacity(3);
	OSNumber * min = OSNumber::withNumber(0ULL, 32), * max = OSNumber::withNumber(65536ULL, 32);
	OSNumber * now = OSNumber::withNumber((unsigned long long) value, 32);

	if (parameters != NULL && brightness != NULL && min != NULL && max != NULL && now != NULL) {
		brightness->setObject("min", min);
		brightness->setObject("max", max);
		brightness->setObject("value", now);
		parameters->setObject("brightness", brightness);
		setProperty("IODisplayParameters", parameters);
	}
	OSSafeReleaseNULL(parameters);
	OSSafeReleaseNULL(brightness);
	OSSafeReleaseNULL(min);
	OSSafeReleaseNULL(max);
	OSSafeReleaseNULL(now);
}

/* a number, or a dictionary with "value" in it */
static bool
backlightNumber(OSObject * object, uint64_t * out)
{
	OSNumber * number = OSDynamicCast(OSNumber, object);
	OSDictionary * dict = OSDynamicCast(OSDictionary, object);

	if (number == NULL && dict != NULL) {
		number = OSDynamicCast(OSNumber, dict->getObject("value"));
	}
	if (number == NULL) {
		return false;
	}
	*out = number->unsigned64BitValue();
	return true;
}

IOReturn
AppleARMBacklight::setProperties(OSObject * properties)
{
	OSDictionary * dict = OSDynamicCast(OSDictionary, properties), * parameters;
	uint64_t value = 0;
	bool found = false;

	if (dict == NULL) {
		return kIOReturnBadArgument;
	}
	if (gBacklightCalls++ < 40) {
		OSCollectionIterator * keys = OSCollectionIterator::withCollection(dict);
		OSSymbol * key;

		while (keys != NULL && (key = OSDynamicCast(OSSymbol, keys->getNextObject())) != NULL) {
			OSNumber * shown = OSDynamicCast(OSNumber, dict->getObject(key));

			IOLog("AppleARMBacklight: setProperties: key %s = %s%llu\n", key->getCStringNoCopy(),
			    shown != NULL ? "" : "(not a number) ", shown != NULL ? shown->unsigned64BitValue() : 0ULL);
		}
		OSSafeReleaseNULL(keys);
	}
	/*
	 * (2026-11-23) iOS 27's CoreBrightness (__SetBLDriverNitsValue, 24A437) sets "brightness-nits": SInt32, nits in 16.16.
	 * 500 nits = full (the calibration published by AppleARMBacklightCalibration), so level65536 = value / 500.
	 */
	if (backlightNumber(dict->getObject("brightness-nits"), &value)) {
		uint64_t level = (value & 0xffffffffULL) / 500;

		if (gBacklightCalls < 40) {
			IOLog("AppleARMBacklight: brightness-nits %llu.%02llu -> level %llu/65536\n", (value & 0xffffffffULL) >> 16,
			    ((value & 0xffffULL) * 100) >> 16, level);
		}
		if (level > 65536) {
			level = 65536;
		}
		hakios_backlight_from_ios((uint32_t) level);
		publish((uint32_t) level);
		return kIOReturnSuccess;
	}
	parameters = OSDynamicCast(OSDictionary, dict->getObject("IODisplayParameters"));
	if (parameters != NULL) {
		found = backlightNumber(parameters->getObject("brightness"), &value);
	}
	if (!found) {
		found = backlightNumber(dict->getObject("brightness"), &value);
	}
	if (found) {
		uint32_t level = (uint32_t) (value > 65536 ? 65536 : value);

		hakios_backlight_from_ios(level);
		publish(level);
		return kIOReturnSuccess;
	}
	if (backlightNumber(dict->getObject("BrightnessMilliNits"), &value)) {
		/* (500 nits taken as full; the panel's own maximum is not known here) */
		uint64_t level = value * 65536 / 500000;

		hakios_backlight_from_ios((uint32_t) (level > 65536 ? 65536 : level));
		return kIOReturnSuccess;
	}
	return kIOReturnSuccess;
}

/*
 * (2026-11-23) What iOS 27's CoreBrightness reads from this service besides IODisplayParameters (24A437, disassembled):
 *  - "backlight-calibration-parameters" (-[CBBacklightNode getBacklightCalibrationParser:]): a dictionary of numbers in 16.16
 *    fixed point, keys lMaxProduct lMidProduct lMinProduct lMaxPanel lMidPanel lMinPanel (milliAmps2NitsScaleFactor optional).
 *    Without it getBacklightCalibration: fails and DisplayCreateWithCapabilitiesAndID's fallback reads the marketing table
 *    before there is one (+0x448, ldr s2,[NULL]): the backboardd crash loop.
 *  - "backlight-marketing-table" (-[CBBacklightNode copyMarketingTable] -> loadIOFixedArray:): data, uint32 16.16 nits per
 *    point, length a multiple of 4.
 * Nits: Apple's own fallback numbers (400 / 140 / 5); max 500 matches setProperties' BrightnessMilliNits scale.
 */
static void
AppleARMBacklightCalibration(IOService * backlight)
{
	static const struct { const char * key; uint32_t nits; } calibration[] = {
		{ "lMaxProduct", 500 }, { "lMidProduct", 140 }, { "lMinProduct", 5 },
		{ "lMaxPanel", 500 }, { "lMidPanel", 140 }, { "lMinPanel", 5 },
	};
	/* 17 points, slider 0 .. 1 in steps of 1/16: 5 nits up to 500 along a square curve */
	uint32_t table[17];
	OSDictionary * dict = OSDictionary::withCapacity(6);
	OSData * data;

	for (unsigned i = 0; dict != NULL && i < sizeof(calibration) / sizeof(calibration[0]); i++) {
		OSNumber * number = OSNumber::withNumber((unsigned long long) calibration[i].nits << 16, 32);

		if (number != NULL) {
			dict->setObject(calibration[i].key, number);
			number->release();
		}
	}
	if (dict != NULL) {
		backlight->setProperty("backlight-calibration-parameters", dict);
		dict->release();
	}
	for (unsigned i = 0; i < 17; i++) {
		/* nits = 5 + 495 * (i/16)^2, in 16.16 */
		table[i] = (uint32_t) ((5ULL << 16) + ((495ULL << 16) * i * i) / 256);
	}
	data = OSData::withBytes(table, sizeof(table));
	if (data != NULL) {
		backlight->setProperty("backlight-marketing-table", data);
		data->release();
	}
}

static void
AppleARMBacklightStart(IOService * provider)
{
	AppleARMBacklight * backlight;
	uint32_t mode = 0;

	if (!PE_parse_boot_argn("backlight", &mode, sizeof(mode)) || mode < 2) {
		return;
	}
	/*
	 * (2026-11-23) only with backlight_ios=1: iOS 27's CoreBrightness takes this service and then reads a table of floats this one
	 * does not give (DisplayCreateWithCapabilitiesAndID + 0x448, a NULL table): backboardd crashed in a loop, the screen never came
	 */
	/* (11-23 13:00) fixed by AppleARMBacklightCalibration + brightness-nits: ON by default now; backlight_ios=0 turns it off */
	mode = 1;
	PE_parse_boot_argn("backlight_ios", &mode, sizeof(mode));
	if (mode == 0) {
		return;
	}
	backlight = OSTypeAlloc(AppleARMBacklight);
	if (backlight == NULL || !backlight->init() || !backlight->attach(provider)) {
		OSSafeReleaseNULL(backlight);
		return;
	}
	backlight->setName("backlight");
	backlight->setProperty("backlight-control", kOSBooleanTrue);
	AppleARMBacklightCalibration(backlight);
	backlight->publish(65536 * 6 / 10);
	backlight->registerService();
	backlight->release();
	IOLog("AppleARMBacklight: published (CoreBrightness's slider -> the kernel's backlight)\n");
}


void
MiniIOMobileFramebufferStart(IOService * provider)
{
	AppleARMBacklightStart(provider);       /* (popsicle) */
	IOMobileFramebuffer * fb = OSTypeAlloc(IOMobileFramebuffer);

	if (fb == NULL || !fb->init() || !fb->attach(provider)) {
		OSSafeReleaseNULL(fb);
		return;
	}
	if (fb->start(provider)) {
		publishDisplayNode();
		publishAccelerator(provider);
	} else {
		fb->detach(provider);
	}
	fb->release();
}
