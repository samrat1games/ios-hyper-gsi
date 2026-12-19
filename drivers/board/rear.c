/*
 * (popsicle) The rear screen: "xiaomi p2 42 06 0a sec", 596 x 976, command mode with DSC, on DSI controller 1 (0x09ac3000).
 * Port of our iOS 16.5 kernel's bsd/dev/hakios.dsi.c (rear_off, rear_dcs, rear_long_dcs, rear_device_start, rear_thread;
 * 2026-11-16) to the iOS 27 tree's driver layout. Goes to drivers/board/rear.c (-> bsd/dev/board/rear.c, kernel/lib.sh).
 *
 * What the bootloader leaves (16.5 dump, STATUS.md 11-16 14:00): CTL1 -> VIG2 -> LM2 -> PP2 -> DSC2 -> INTF2 -> DSI1, the pipe
 * VIG2 reading a 596 x 976 32-bit picture (B G R A in memory, stride 2384) at 0xfd3f0400 -- inside Mu's Display_Reserved
 * (0xfc800000 + 0x2b00000), right after the main screen's 1200 x 2608 picture -- and INTF2 auto-refreshing it every frame
 * (TEAR_AUTOREFRESH_CONFIG 0x80000001). So: writing the picture there is drawing; the panel needs only DCS commands.
 *
 * What Darwin sees (names kept from 16.5, so reard and the Control Center module are unchanged):
 *   /dev/hakios-rear              pwrite a 596 x 976 BGRA picture at 0 (the panel's own orientation)
 *   kern.hakios.rear_power        1 on, 0 asleep (DCS 0x11 + 0x29 / 0x28 + 0x10), any user may write
 *   kern.hakios.rear_brightness   0..4095, the panel's 0x51 (big-endian), default 0x300, any user may write
 *   kern.hakios.rear_frames       pictures put on the panel
 *
 * Boot-args: rear=0 leaves the panel as the bootloader left it (logo on, no device); default 1 = the panel OFF at ~3 s
 * (against burn-in, as 16.5's default rear_off) and the device + thread for reard. rear_test=1: bands + panel on (16.5's test).
 *
 * Commands go by DSI command DMA from memory, the way 16.5 sent them and the bootloader did (Linux msm dsi_host, 6G layout:
 * DMA_BASE 0x48, DMA_LEN 0x4c, TRIG_CTRL 0x84, TRIG_DMA 0x90, INTR_CTRL 0x110 bit 0 = CMD_DMA_DONE). The packet lives in the
 * last page of the loader's 32-bit memory (lowdma= + lowdma_mb=): backlight.c's main-panel packet is at +0 of that page
 * (backlight_dma=1), ours at +256 -- never the same bytes. Every command first checks the display block is powered and its
 * register clock runs (the board's clocks { }: GCC disp AHB, the MDSS GDSC, the MDSS AHB branch), as backlight.c does.
 *
 * (rear-fix 2026-11-24) rear_send(): pending statuses all cleared as 16.5 did, MDP/DMA busy waited out and TRIG_CTRL's
 * BLOCK_DMA_WITHIN_FRAME set as backlight.c's DSI 0 path (boot-arg rear_block=0 skips that), registers logged for the first
 * 16 sends ("rear: send N: ..."). Reason: the 11-24 21:05 boot acknowledged every command and the panel followed none.
 */
#include <kern/clock.h>
#include <kern/thread.h>
#include <kern/sched_prim.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <mach/vm_param.h>
#include <machine/machine_routines.h>
#include <miscfs/devfs/devfs.h>
#include <pexpert/pexpert.h>
#include <sys/conf.h>
#include <sys/sysctl.h>
#include <sys/systm.h>
#include <sys/uio.h>

#include "kernel.h"
#include "board.h"
#include "log.h"

#define say hakios_say

#define HAKIOS_MMIO_SYNC
#include "mmio.h"
#include "time.h"

/* ---- popsicle's rear panel (constants: one board has it; a board key rear { } can replace them later) ---- */
#define REAR_DSI                0x09ac3000u     /* DSI controller 1 ("qcom,mdss_dsi_ctrl1@9ac3000"; 16.5: DSI_BASE + 0x3000) */
#define REAR_FB_PHYS            0xfd3f0400ull   /* VIG2 rec0 SRC0_ADDR as the bootloader left it */
#define REAR_W                  596u
#define REAR_H                  976u
#define REAR_STRIDE             2384u
#define REAR_BRIGHT_DEFAULT     0x300

#define DSI_HW_VERSION          0x000
#define DSI_CTRL                0x004
#define   DSI_CTRL_ENABLE       (1u << 0)
#define   DSI_CTRL_CMD_MODE     (1u << 2)
#define DSI_STATUS0             0x008
#define   DSI_STATUS0_DMA_BUSY  (1u << 1)       /* (Linux DSI_STATUS0_CMD_MODE_DMA_BUSY) */
#define   DSI_STATUS0_MDP_BUSY  (1u << 2)       /* (backlight.c P_MDP_BUSY: waited for before its DMA, which the panel follows) */
#define DSI_FIFO_STATUS         0x00c           /* (6G = Linux dsi.xml + 4; read for the log only) */
#define DSI_ACK_ERR_STATUS      0x068
#define DSI_DLN0_PHY_ERR        0x0b4
#define DSI_TIMEOUT_STATUS      0x0c0
#define DSI_CMD_DMA_CTRL        0x03c
#define DSI_DMA_BASE            0x048
#define DSI_DMA_LEN             0x04c
#define DSI_TRIG_CTRL           0x084
#define   DSI_TRIG_BLOCK_IN_FRAME (1u << 12)    /* BLOCK_DMA_WITHIN_FRAME: backlight.c sets it on DSI 0 (works on 27) */
#define DSI_TRIG_DMA            0x090
#define DSI_INTR_CTRL           0x110
#define   DSI_CMD_DMA_DONE      0x1u
/* the status bits of INTR_CTRL (write 1 clears); the rest are enables and are kept (backlight.c INT_STATUS_BITS) */
#define   INT_STATUS_BITS       (0x1u | 0x100u | 0x400u | 0x1000u | 0x4000u | 0x10000u | 0x100000u | \
	                         0x1000000u | 0x10000000u | 0x40000000u)
#define DSI_SIZE                0x400

#define CBCR_ENABLE             (1u << 0)
#define CBCR_OFF                (1u << 31)
#define GDSC_POWER_ON           (1u << 31)

#define PACKET_OFFSET           256u            /* in the lowdma's last page: backlight.c uses +0..+7 */

static vm_offset_t dsi1, gcc, dispcc;
static uint32_t gcc_ahb, dispcc_gdsc, dispcc_ahb;
static volatile uint8_t *packet;
static uint64_t packet_phys;
static volatile uint8_t *rear_fb;
static bool rear_ready;

static int rear_power_wanted, rear_brightness_wanted = REAR_BRIGHT_DEFAULT;
static uint32_t rear_frames;
static int rear_event;

SYSCTL_DECL(_kern_hakios);              /* (the node: drivers/board/battery.c) */
static int sysctl_rear_int SYSCTL_HANDLER_ARGS;
SYSCTL_PROC(_kern_hakios, OID_AUTO, rear_power, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
    &rear_power_wanted, 0, sysctl_rear_int, "I", "the rear screen: 1 on, 0 asleep");
SYSCTL_PROC(_kern_hakios, OID_AUTO, rear_brightness, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
    &rear_brightness_wanted, 0, sysctl_rear_int, "I", "the rear screen's brightness, 0..4095");
SYSCTL_UINT(_kern_hakios, OID_AUTO, rear_frames, CTLFLAG_RD | CTLFLAG_LOCKED, &rear_frames, 0, "pictures put on the rear screen");
/*
 * (12-09) The rear mirror: the main screen's frames, scaled onto the rear screen by MiniIOMobileFramebuffer.cpp (mirrorDraw), which
 * asks hakios_rear_mirror_target() where to draw. 0 off, 1 fit, 2 fill; the turn's bit 0 reverses the long axis, bit 1 the short.
 */
static int rear_mirror_wanted, rear_mirror_turn = 0;      /* (turn default 0 since mirror2: 3 was upside down) */
static uint32_t rear_mirror_gen, rear_mirror_frames;
SYSCTL_PROC(_kern_hakios, OID_AUTO, rear_mirror, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
    &rear_mirror_wanted, 0, sysctl_rear_int, "I", "the main screen on the rear screen: 0 off, 1 fit, 2 fill");
SYSCTL_PROC(_kern_hakios, OID_AUTO, rear_mirror_turn, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
    &rear_mirror_turn, 0, sysctl_rear_int, "I", "the rear mirror's turn: bit 0 long axis reversed, bit 1 short axis reversed");
static int rear_mirror_x;
SYSCTL_PROC(_kern_hakios, OID_AUTO, rear_mirror_x, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
    &rear_mirror_x, 0, sysctl_rear_int, "I", "fill: the part shown moved along the long axis, in main-screen pixels (0 = the middle)");
SYSCTL_UINT(_kern_hakios, OID_AUTO, rear_mirror_frames, CTLFLAG_RD | CTLFLAG_LOCKED, &rear_mirror_frames, 0,
    "frames mirrored onto the rear screen");

/* a write wakes the thread at once (16.5 polled every 100 ms) */
static int
sysctl_rear_int SYSCTL_HANDLER_ARGS
{
	int error = sysctl_handle_int(oidp, arg1, arg2, req);

	if (error == 0 && req->newptr != USER_ADDR_NULL) {
		rear_mirror_gen++;              /* (a mirror drawn anew, the whole panel cleared first) */
		thread_wakeup(&rear_event);
	}
	return error;
}

volatile uint8_t *hakios_rear_mirror_target(uint32_t *mode, uint32_t *turn, uint32_t *gen);
void hakios_rear_mirror_drawn(void);

/* where the rear mirror draws (the picture, 596 x 976, stride 2384), or NULL when it is off */
volatile uint8_t *
hakios_rear_mirror_target(uint32_t *mode, uint32_t *turn, uint32_t *gen)
{
	int m = *(volatile int *)&rear_mirror_wanted;

	if (!rear_ready || rear_fb == NULL || m <= 0 || m > 2) {
		return NULL;
	}
	*mode = (uint32_t)m;
	*turn = (uint32_t)*(volatile int *)&rear_mirror_turn & 3;
	*gen = *(volatile uint32_t *)&rear_mirror_gen;
	return rear_fb;
}

int hakios_rear_mirror_x(void);
int
hakios_rear_mirror_x(void)
{
	return *(volatile int *)&rear_mirror_x;
}

void
hakios_rear_mirror_drawn(void)
{
	rear_mirror_frames++;
}

/* the display block powered and its registers' clock running: as backlight.c dsi_reachable(true) */
static bool
rear_reachable(void)
{
	uint32_t found, clock;

	if (gcc == 0 || dispcc == 0 || dsi1 == 0) {
		return false;
	}
	found = rd(gcc + gcc_ahb);
	if (!(found & CBCR_ENABLE)) {
		wr(gcc + gcc_ahb, found | CBCR_ENABLE);
		spin_us(10);
		if (!(rd(gcc + gcc_ahb) & CBCR_ENABLE)) {
			wr(gcc + gcc_ahb, found);
			return false;
		}
	}
	if (!(rd(dispcc + dispcc_gdsc) & GDSC_POWER_ON)) {
		return false;
	}
	clock = rd(dispcc + dispcc_ahb);
	if (clock & CBCR_OFF) {
		wr(dispcc + dispcc_ahb, clock | CBCR_ENABLE);
		sleep_us(10000);
		if (rd(dispcc + dispcc_ahb) & CBCR_OFF) {
			return false;
		}
	}
	return true;
}

/*
 * One command packet of `length` bytes (already in `packet`) by command DMA; true when the controller says it went.
 *
 * (rear-fix, 2026-11-24) The 21:05 boot: every tap of the Control Center button reached this thread and every command was
 * "sent" (DMA done), yet the user saw the panel neither switch off nor change brightness. Brought back in line with the two
 * sends that the panels DO follow:
 *   - 16.5's rear_dcs(): INTR_CTRL written back as read | DONE -- every pending status bit cleared (write 1 to clear), not
 *     DONE alone (16.5 found 0x501 there: MDP-done statuses left pending by the auto-refresh);
 *   - 27's backlight.c dcs_send_dma() on DSI 0: STATUS0's MDP-busy (and DMA-busy) waited out first (up to 20 ms), and
 *     TRIG_CTRL's BLOCK_DMA_WITHIN_FRAME set (rear_start; boot-arg rear_block=0 leaves TRIG_CTRL as found).
 * And said: the first 16 sends and every failed one print INTR_CTRL / STATUS0 before and after and the error registers --
 * 16.5's lines had them ("INTR_CTRL 00000001, STATUS0 00000000"), so the next log shows where 27 differs.
 */
static unsigned rear_sends;

static bool
rear_send(uint32_t length)
{
	uint32_t intr_before, status_before;
	int waited, idle;

	if (!rear_reachable()) {
		say("rear: send: the display block is not reachable (power / register clock)\n");
		return false;
	}
	__asm__ volatile ("dsb sy" ::: "memory");
	for (idle = 0; idle < 40 && (rd(dsi1 + DSI_STATUS0) & (DSI_STATUS0_MDP_BUSY | DSI_STATUS0_DMA_BUSY)); idle++) {
		spin_us(500);
	}
	intr_before = rd(dsi1 + DSI_INTR_CTRL);
	status_before = rd(dsi1 + DSI_STATUS0);
	wr(dsi1 + DSI_INTR_CTRL, intr_before | DSI_CMD_DMA_DONE);      /* (16.5: all pending statuses cleared, masks kept) */
	wr(dsi1 + DSI_DMA_BASE, (uint32_t)packet_phys);
	wr(dsi1 + DSI_DMA_LEN, length);
	__asm__ volatile ("dsb sy" ::: "memory");
	wr(dsi1 + DSI_TRIG_DMA, 1);
	for (waited = 0; waited < 50 && !(rd(dsi1 + DSI_INTR_CTRL) & DSI_CMD_DMA_DONE); waited++) {
		sleep_ms(1);
	}
	if (rear_sends++ < 16 || waited >= 50) {
		/* (two lines: the log keeps lines short) */
		say("rear: send %u: %u bytes [%02x %02x %02x %02x %02x %02x] %s after %d ms (busy waited %d x 0.5 ms)\n",
		    rear_sends, length, packet[0], packet[1], packet[2], packet[3], packet[4], packet[5],
		    waited < 50 ? "done" : "NO DONE", waited, idle);
		say("rear: send %u: INTR_CTRL %08x -> %08x, STATUS0 %08x -> %08x, FIFO %08x, ACK_ERR %08x, PHY_ERR %08x, "
		    "TIMEOUT %08x, TRIG_CTRL %08x, DMA_CTRL %08x\n", rear_sends, intr_before, rd(dsi1 + DSI_INTR_CTRL), status_before,
		    rd(dsi1 + DSI_STATUS0), rd(dsi1 + DSI_FIFO_STATUS), rd(dsi1 + DSI_ACK_ERR_STATUS), rd(dsi1 + DSI_DLN0_PHY_ERR),
		    rd(dsi1 + DSI_TIMEOUT_STATUS), rd(dsi1 + DSI_TRIG_CTRL), rd(dsi1 + DSI_CMD_DMA_CTRL));
	}
	wr(dsi1 + DSI_INTR_CTRL, rd(dsi1 + DSI_INTR_CTRL) | DSI_CMD_DMA_DONE);
	return waited < 50;
}

/* DCS short write without a parameter: {cmd, 0, 0x05, 0x80 (last)} -- Linux dsi_cmd_dma_add() */
static bool
rear_dcs(uint8_t command, const char *what)
{
	bool ok;

	packet[0] = command; packet[1] = 0x00; packet[2] = 0x05; packet[3] = 0x80;
	ok = rear_send(4);
	say("rear: DCS 0x%02x (%s) %s\n", command, what, ok ? "sent" : "NOT acknowledged");
	return ok;
}

/* DCS long write of two bytes: {3, 0, 0x39, 0xc0 (last + long)}, cmd, a, b, 0xff (padding) */
static bool
rear_long_dcs(uint8_t command, uint8_t a, uint8_t b)
{
	packet[0] = 3; packet[1] = 0; packet[2] = 0x39; packet[3] = 0xc0;
	packet[4] = command; packet[5] = a; packet[6] = b; packet[7] = 0xff;
	return rear_send(8);
}

static void
rear_panel_off(void)
{
	if (rear_dcs(0x28, "display off")) {
		sleep_ms(30);
		if (rear_dcs(0x10, "sleep in")) {
			sleep_ms(120);
		}
	}
}

static void
rear_panel_on(void)
{
	if (rear_dcs(0x11, "sleep out")) {
		sleep_ms(120);
		rear_dcs(0x29, "display on");
		sleep_ms(20);
	}
}

/* ---- /dev/hakios-rear ------------------------------------------------------------------------------- */

static int
rear_write(__unused dev_t dev, struct uio *uio, __unused int ioflag)
{
	const off_t size = (off_t)REAR_STRIDE * REAR_H;
	off_t at = uio_offset(uio);
	int error;

	if (rear_fb == NULL) {
		return ENXIO;
	}
	if (at < 0 || at >= size) {
		return EINVAL;
	}
	if (*(volatile int *)&rear_mirror_wanted > 0) {
		uio_update(uio, uio_resid(uio));        /* (mirroring: reard's picture taken, not drawn) */
		return 0;
	}
	error = uiomove((caddr_t)(uintptr_t)(rear_fb + at), (int)MIN(uio_resid(uio), size - at), uio);
	if (error == 0 && uio_offset(uio) >= size) {
		rear_frames++;
	}
	return error;
}

static int
rear_open(__unused dev_t dev, __unused int flags, __unused int type, __unused struct proc *p)
{
	return 0;
}

static const struct cdevsw rear_cdevsw = {
	.d_open = rear_open, .d_close = rear_open, .d_read = eno_rdwrt, .d_write = rear_write,
	.d_ioctl = eno_ioctl, .d_stop = eno_stop, .d_reset = eno_reset, .d_select = eno_select,
	.d_mmap = eno_mmap, .d_strategy = eno_strat, .d_type = 0
};

/* ---- the thread: power and brightness as asked ------------------------------------------------------ */

static void
rear_thread(void *arg, wait_result_t wr_)
{
	int power = 0, brightness = -1;

	(void)arg;
	(void)wr_;
	for (;;) {
		int want_power = *(volatile int *)&rear_power_wanted != 0 || *(volatile int *)&rear_mirror_wanted > 0;
		int want_bright = *(volatile int *)&rear_brightness_wanted;

		want_bright = want_bright < 0 ? 0 : want_bright > 4095 ? 4095 : want_bright;
		if (want_power != power) {
			if (want_power) {
				rear_panel_on();
				brightness = -1;        /* (sent again after waking) */
			} else {
				rear_panel_off();
			}
			power = want_power;
		}
		if (power && want_bright != brightness) {
			bool ok = rear_long_dcs(0x51, (uint8_t)(want_bright >> 8), (uint8_t)want_bright);

			say("rear: brightness %d %s\n", want_bright, ok ? "sent" : "NOT acknowledged");
			brightness = want_bright;
		}
		/* (woken by a sysctl write; a 1 s timeout as a safety net) */
		assert_wait_timeout(&rear_event, THREAD_UNINT, 1000, NSEC_PER_MSEC);
		thread_block(THREAD_CONTINUE_NULL);
	}
}

static void
rear_test_picture(void)
{
	for (uint32_t y = 0; y < REAR_H; y++) {
		volatile uint32_t *row = (volatile uint32_t *)(rear_fb + y * REAR_STRIDE);
		uint32_t band = y < REAR_H / 3 ? 0xffff0000u : y < 2 * REAR_H / 3 ? 0xff00ff00u : 0xff0000ffu;

		for (uint32_t x = 0; x < REAR_W; x++) {
			row[x] = (x < 12 || x >= REAR_W - 12 || y < 12 || y >= REAR_H - 12) ? 0xffffffffu : band;
		}
	}
	__asm__ volatile ("dsb sy" ::: "memory");
}

static void
rear_start(void *arg, wait_result_t wr_)
{
	const struct hakios_board *board = hakios_board();
	uint64_t low = 0;
	uint32_t mb = 0, test = 0, control;
	volatile uint8_t *page;
	thread_t thread;
	int major;

	(void)arg;
	(void)wr_;
	sleep_ms(3000);         /* (16.5: at ~3 s, the bootloader's display state settled) */
	if (board == NULL || board->clocks.gcc == 0 || board->clocks.dispcc == 0) {
		say("rear: the board's clocks { } are not known: nothing done\n");
		goto out;
	}
	if (!PE_parse_boot_argn("lowdma", &low, sizeof(low)) || low == 0 ||
	    !PE_parse_boot_argn("lowdma_mb", &mb, sizeof(mb)) || mb == 0) {
		say("rear: no lowdma=/lowdma_mb= from the loader: no memory below 4 GB for the commands, nothing done\n");
		goto out;
	}
	gcc = ml_io_map(board->clocks.gcc, 0x80000);
	gcc_ahb = board->clocks.gcc_disp_ahb_cbcr;
	dispcc = ml_io_map(board->clocks.dispcc, 0x20000);
	dispcc_gdsc = board->clocks.dispcc_mdss_gdscr;
	dispcc_ahb = board->clocks.dispcc_mdss_ahb_cbcr;
	dsi1 = ml_io_map(REAR_DSI, DSI_SIZE);
	if (!rear_reachable()) {
		say("rear: the display block is off or its registers have no clock: nothing done\n");
		goto out;
	}
	control = rd(dsi1 + DSI_CTRL);
	if ((control & (DSI_CTRL_ENABLE | DSI_CTRL_CMD_MODE)) != (DSI_CTRL_ENABLE | DSI_CTRL_CMD_MODE)) {
		say("rear: DSI 1 CTRL %#x is not enabled in command mode (the bootloader did not leave the rear panel): nothing done\n",
		    control);
		goto out;
	}
	packet_phys = low + (uint64_t)mb * 1024 * 1024 - PAGE_SIZE + PACKET_OFFSET;
	page = (volatile uint8_t *)ml_io_map_wcomb((vm_offset_t)(packet_phys & ~(uint64_t)PAGE_MASK), PAGE_SIZE);
	rear_fb = (volatile uint8_t *)ml_io_map_wcomb((vm_offset_t)(REAR_FB_PHYS & ~0xfffull),
	    round_page(REAR_STRIDE * REAR_H + (REAR_FB_PHYS & 0xfff)));
	if (page == NULL || rear_fb == NULL) {
		rear_fb = NULL;
		say("rear: cannot map the packet page or the picture\n");
		goto out;
	}
	/* lowdma= is 4 KB-aligned, not 16 KB (0xb3e21000): the packet is at its own offset in the 16 KB page mapped. Until
	 * 11-24 it was written at +PACKET_OFFSET of the rounded-down page while the DMA read the real address ("done", no effect). */
	packet = page + (packet_phys & PAGE_MASK);
	rear_fb += REAR_FB_PHYS & 0xfff;
	say("rear: DSI 1 version %#x CTRL %#x CMD_DMA_CTRL %#x TRIG_CTRL %#x; packet %#llx, picture %#llx\n",
	    rd(dsi1 + DSI_HW_VERSION), control, rd(dsi1 + DSI_CMD_DMA_CTRL), rd(dsi1 + DSI_TRIG_CTRL), packet_phys, REAR_FB_PHYS);
	/* (rear-fix) commands between the auto-refreshed frames, as backlight.c's DSI 0 sends; rear_block=1 sets it; default as found */
	{
		uint32_t block = 0;             /* (16.5 never set it here; its sends worked) */

		(void)PE_parse_boot_argn("rear_block", &block, sizeof(block));
		if (block != 0) {
			wr(dsi1 + DSI_TRIG_CTRL, rd(dsi1 + DSI_TRIG_CTRL) | DSI_TRIG_BLOCK_IN_FRAME);
			say("rear: TRIG_CTRL %#x (BLOCK_DMA_WITHIN_FRAME on; rear_block=1)\n", rd(dsi1 + DSI_TRIG_CTRL));
		}
	}

	if (PE_parse_boot_argn("rear_test", &test, sizeof(test)) && test != 0) {
		rear_test_picture();
		rear_panel_on();
		say("rear: test: brightness 0x0300 %s\n", rear_long_dcs(0x51, 0x03, 0x00) ? "sent" : "NOT acknowledged");
		rear_power_wanted = 1;
	} else {
		rear_panel_off();       /* the bootloader's logo off at every boot; reard turns the panel on with its first picture */
	}
	major = cdevsw_add(-1, &rear_cdevsw);
	if (major < 0 || devfs_make_node(makedev(major, 0), DEVFS_CHAR, UID_ROOT, GID_WHEEL, 0666, "hakios-rear") == NULL) {
		say("rear: /dev/hakios-rear cannot be made\n");
		goto out;
	}
	if (kernel_thread_start(rear_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_set_thread_name(thread, "rear screen");
		thread_deallocate(thread);
	}
	(void)PE_parse_boot_argn("rear_mirror", &rear_mirror_wanted, sizeof(rear_mirror_wanted));
	(void)PE_parse_boot_argn("rear_mirror_turn", &rear_mirror_turn, sizeof(rear_mirror_turn));
	(void)PE_parse_boot_argn("rear_mirror_x", &rear_mirror_x, sizeof(rear_mirror_x));
	if (rear_mirror_wanted > 0) {
		say("rear mirror: %d (1 fit, 2 fill), turn %d, x %d, from the boot-args\n", rear_mirror_wanted, rear_mirror_turn,
		    rear_mirror_x);
		thread_wakeup(&rear_event);
	}
	rear_ready = true;
	say("rear: /dev/hakios-rear ready (%u x %u); kern.hakios.rear_power / rear_brightness\n", REAR_W, REAR_H);
out:
	thread_terminate(current_thread());
}

void hakios_rear_init(void);
void
hakios_rear_init(void)
{
	uint32_t on = 1;
	thread_t thread;

	if (!hakios_board_has(HAKIOS_HAS_REAR_DISPLAY)) {
		return;
	}
	(void)PE_parse_boot_argn("rear", &on, sizeof(on));
	if (on == 0) {
		say("rear: rear=0: the rear panel left as the bootloader left it\n");
		return;
	}
	if (kernel_thread_start(rear_start, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}
