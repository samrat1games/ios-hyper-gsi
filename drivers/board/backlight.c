/*
 * The panel's light, for any device: one driver; what differs between devices is the board's data
 * (board/board.h, from arch/arm64/boot/dts/NAME/board.dts), and the arithmetic is board/backlight_core.h
 * (tested on the host: workbench/backlight_test.c, and the driver itself: workbench/backlight_driver_test.c).
 *
 * What Darwin sees: the sysctls hw.backlight.* (any user may write the first four; the injected library
 * components/brightness/inject_brightness.c is who does, for the slider of Control Center and Settings and
 * for the switch of automatic brightness):
 *
 *   level      0 to 1000: the slider (Darwin's DisplayBrightness times 1000). Written while the brightness
 *              is automatic, it moves the automatic curve by the difference, as on an iPhone
 *   auto       0 or 1: automatic brightness (Darwin's DisplayBrightnessAuto)
 *   power      the display: 1 on, 0 off (the panel dark), 2 dimmed (at most level 150); written by
 *              components/brightness/inject_backlight.c from Darwin's display modes (the side button, the idle timer)
 *   lux        the ambient light in thousandths of a lux. Written: a reading of the "virtual" sensor
 *              (QEMU, tests, or user space with a sensor of its own); read: the light in use
 *   cap        the most it may show while the phone is hot (bsd/dev/board/thermal.c), 1000 otherwise
 *   shown      what is on the panel now, 0 to 1000 (it moves towards the level, see bl_step())
 *   raw        the last number the panel was given (backend dcs)
 *   offset     the user's move of the automatic curve
 *   backend    "dcs", "soft" or "none"; als: where the light readings come from
 *
 * A driver of a real light sensor reports with hakios_als_report(millilux, name).
 *
 * The backends:
 *
 *   dcs    MIPI DCS set_display_brightness (0x51) to a DSI panel, through a Qualcomm DSI controller
 *          (2.2 or later: SM7325, SM7350, SM8x50 ...) in its command FIFO -- the controller's "test
 *          pattern" store, which Linux's display driver uses where it may not use memory. The
 *          controller is the one the firmware set the panel going with; nothing of its setup is
 *          changed, only a command added. Every read and write is behind the same checks of clocks as
 *          the display scan (bsd/dev/board/adreno.c): the display block's power switch and the bus
 *          clock of its registers. A command that could not be sent is tried again a moment later;
 *          three in a row the controller does not report sent within 20 ms stop this backend for the
 *          run (but for one last try at the run's end, to leave the panel lit for the loader).
 *   soft   no panel to tell: the display driver (MiniIOMobileFramebuffer.cpp) darkens every pixel on
 *          its way to the panel, from a copy in memory, so a new level is shown at once even when no
 *          new frame comes. Works anywhere (QEMU); costs a copy of each frame.
 *   none   nothing (the default where nothing is known and backlight=0).
 *
 * Boot-args (each overrides the profile of the board, so another device can be tried without a new
 * kernel):
 *
 *   backlight=0        off (default): nothing touched, no sysctls answer anything but "none"
 *   backlight=1        the profile's backend, read only: the DSI controller's version and state logged
 *   backlight=2        the profile's backend in use
 *   bl_backend=dcs|soft|none
 *   bl_dsi=ADDRESS     the DSI controller's registers (physical)
 *   bl_min= bl_max=    the panel's numbers for the lowest and the highest brightness
 *   bl_bytes=1|2       how many bytes the panel's 0x51 takes; bl_le=1: least significant first
 *   bl_level=N         the level at boot (default 600)
 *   bl_auto=1          automatic brightness from the start
 *   bl_floor=N         backend soft: what is kept of a pixel at level 0, of 256 (default 24)
 *
 * Adding a device: backlight { } in its arch/arm64/boot/dts/NAME/board.dts -- the panel's
 * qcom,mdss-dsi-bl-min-level / -max-level, qcom,mdss-dsi-bl-inverted-dbv (MSB first), the panel's mode --
 * and in its SoC's file the DSI controller (mdss_dsi0 "dsi_ctrl") and the display clock controller's
 * offsets (Linux dispcc-*.c). `tools/boards.py new --dts` reads most of it from the device tree. Until
 * then the boot-args above do the same, and a board not described at all gets backend soft.
 */
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <sys/proc.h>       /* (popsicle: proc_selfname, for the write log) */
#include <sys/sysctl.h>
#include <sys/systm.h>

#include "kernel.h"
#include "backlight_core.h"
#include "board.h"
#include "log.h"

#define say hakios_say

/* ---- what differs between devices ----------------------------------------------------------------- */

enum bl_backend { BL_NONE, BL_DCS, BL_SOFT };
static const char *const bl_backend_names[] = { "none", "dcs", "soft" };

/*
 * What is used: the board's values (board/board.h: arch/arm64/boot/dts/NAME/board.dts backlight { }, and its SoC's
 * clocks { } and display { }) with the boot-args over them.
 */
struct bl_profile {
	const char *board;              /* /chosen darwin-board */
	enum bl_backend backend;
	/* backend dcs */
	uint32_t dsi;                   /* the DSI controller's registers (dt: mdss_dsi0 "dsi_ctrl") */
	uint32_t raw_min, raw_max;      /* the panel's numbers: qcom,mdss-dsi-bl-min-level, -max-level (without HBM) */
	uint32_t raw_restore;           /* what the panel is left at for the loader (qcom,mdss-brightness-init-level) */
	uint8_t bytes;                  /* 0x51 takes 1 or 2 bytes */
	bool little_endian;             /* (2 bytes) least significant first: no qcom,mdss-dsi-bl-inverted-dbv */
	bool video_mode;                /* a video-mode panel: commands go between frames */
	/* the clocks the DSI controller's registers need (the same chain as the display scan) */
	uint32_t gcc, gcc_disp_ahb_cbcr;
	uint32_t dispcc, dispcc_core_gdscr, dispcc_ahb_cbcr;
};

/* the profile in use: the board's, with the boot-args over it */
static struct bl_profile profile;
static uint32_t mode;                   /* backlight=: 0 off, 1 look only, 2 in use */
static bool chosen;
/* (the display driver asks, from its own thread, while the drivers are started: the second to ask waits for the first's answer) */
static LCK_GRP_DECLARE(bl_lock_group, "backlight");
static LCK_MTX_DECLARE(bl_choose_lock, &bl_lock_group);

static void
bl_choose(void)
{
	const struct hakios_board *board = hakios_board();
	char backend[8];
	uint32_t value;

	lck_mtx_lock(&bl_choose_lock);
	if (chosen) {
		lck_mtx_unlock(&bl_choose_lock);
		return;
	}
	bzero(&profile, sizeof(profile));
	if (board == NULL) {
		profile.backend = BL_SOFT;      /* a board the table has not got: only what is safe anywhere */
		profile.board = "unknown";
	} else {
		profile.board = board->name;
		profile.backend = board->backlight.type == HAKIOS_BACKLIGHT_DCS ? BL_DCS :
		    board->backlight.type == HAKIOS_BACKLIGHT_SOFT ? BL_SOFT : BL_NONE;
		profile.dsi = board->backlight.dsi;
		profile.raw_min = board->backlight.raw_min;
		profile.raw_max = board->backlight.raw_max;
		profile.raw_restore = board->backlight.raw_restore;
		profile.bytes = board->backlight.bytes;
		profile.little_endian = board->backlight.lsb_first != 0;
		profile.video_mode = board->backlight.video_mode != 0;
		profile.gcc = board->clocks.gcc;
		profile.gcc_disp_ahb_cbcr = board->clocks.gcc_disp_ahb_cbcr;
		profile.dispcc = board->clocks.dispcc;
		profile.dispcc_core_gdscr = board->clocks.dispcc_mdss_gdscr;
		profile.dispcc_ahb_cbcr = board->clocks.dispcc_mdss_ahb_cbcr;
	}
	if (!PE_parse_boot_argn("backlight", &mode, sizeof(mode))) {
		mode = 0;
	}
	mode = mode > 2 ? 2 : mode;
	if (PE_parse_boot_argn("bl_backend", backend, sizeof(backend))) {
		profile.backend = strcmp(backend, "dcs") == 0 ? BL_DCS : strcmp(backend, "soft") == 0 ? BL_SOFT : BL_NONE;
	}
	if (PE_parse_boot_argn("bl_dsi", &value, sizeof(value))) {
		profile.dsi = value;
	}
	if (PE_parse_boot_argn("bl_min", &value, sizeof(value))) {
		profile.raw_min = value;
	}
	if (PE_parse_boot_argn("bl_max", &value, sizeof(value))) {
		profile.raw_max = value;
	}
	if (PE_parse_boot_argn("bl_bytes", &value, sizeof(value))) {
		profile.bytes = (uint8_t)value;
	}
	if (PE_parse_boot_argn("bl_le", &value, sizeof(value))) {
		profile.little_endian = value != 0;
	}
	if (mode == 0) {
		profile.backend = BL_NONE;
	}
	/*
	 * A lowest number of 0 would make the slider's lowest a black panel (Darwin's lowest brightness is dim,
	 * not dark: dark is the display off); one byte holds no more than 255.
	 */
	if (profile.backend == BL_DCS && (profile.dsi == 0 || profile.dispcc == 0 || profile.gcc == 0 ||
	    profile.raw_min == 0 || profile.raw_max <= profile.raw_min || (profile.bytes != 1 && profile.bytes != 2) ||
	    (profile.bytes == 1 && profile.raw_max > 0xff))) {
		say("backlight: %s: no complete DCS profile (DSI %#x, %u to %u, %u bytes): nothing done\n", profile.board,
		    profile.dsi, profile.raw_min, profile.raw_max, profile.bytes);
		profile.backend = BL_NONE;
	}
	chosen = true;                  /* (last: whoever finds it set finds the profile filled) */
	lck_mtx_unlock(&bl_choose_lock);
}

/* ---- state ------------------------------------------------------------------------------------- */

static volatile uint32_t user_level = 600;      /* the slider */
static volatile uint32_t automatic;             /* automatic brightness */
static volatile uint32_t power = 1;             /* the display: 0 off, 1 on, 2 dimmed (hw.backlight.power) */
static volatile uint32_t thermal_cap = BL_LEVEL_MAX;    /* the most the panel may show while the phone is hot */
static volatile int32_t auto_offset;            /* the user's move of the curve */
static volatile uint32_t ambient_mlx = 300000;  /* the light around, thousandths of a lux (an office until told) */
static const char *ambient_source = "virtual";
static volatile uint32_t shown_level;           /* on the panel now, 0 to 1000 */
static uint64_t auto_off_at;                    /* (12-03) when automatic went off (mach time; 0: long ago) */
static volatile uint32_t shown_raw;
static volatile uint32_t soft_dim = 256;        /* backend soft: what the display driver keeps of a pixel */
static uint32_t soft_floor = 24;
static bool broken;                             /* backend dcs: something went wrong, nothing more is written */
static uint32_t unsent;                         /* backend dcs: commands not sent in time, one after another */
static bool error_said;                         /* backend dcs: the controller's error said, for the commands since */
static int poke;                                /* the thread's wait channel */
static void (*soft_redraw)(void);

static volatile uint32_t pokes;                 /* how many times it was poked: what a turn of the thread read may be older */

static void
bl_poke(void)
{
	pokes++;
	thread_wakeup(&poke);
}

/* ---- backend dcs: a Qualcomm DSI controller (dsi_ctrl_reg.h, dsi_ctrl_hw_cmn.c of Linux's SDE driver) --- */

#define DSI_HW_VERSION                  0x000
#define DSI_CTRL                        0x004
#define   DSI_CTRL_ENABLE               (1u << 0)
#define   DSI_CTRL_VIDEO_MODE           (1u << 1)
#define   DSI_CTRL_CMD_MODE             (1u << 2)
#define DSI_STATUS                      0x008
#define   DSI_STATUS_CMD_MDP_BUSY       (1u << 2)
#define DSI_COMMAND_MODE_DMA_CTRL       0x03c
#define   DMA_CTRL_EMBEDDED             (1u << 28)
#define   DMA_CTRL_LOW_POWER            (1u << 26)
#define   DMA_CTRL_BROADCAST            (3u << 30)
#define DSI_DMA_CMD_LENGTH              0x04c
#define DSI_CMD_MODE_DMA_SW_TRIGGER     0x090
#define DSI_INT_CTRL                    0x110
#define   INT_CMD_DMA_DONE              (1u << 0)
#define   INT_VIDEO_DONE                (1u << 16)
#define   INT_ERROR                     (1u << 24)
/* the status bits of INT_CTRL (written 1: cleared); the others enable interrupts and are kept as they are */
#define   INT_STATUS_BITS               (0x1u | 0x100u | 0x400u | 0x1000u | 0x4000u | 0x10000u | 0x100000u | \
	                                 0x1000000u | 0x10000000u | 0x40000000u)
#define DSI_TEST_PATTERN_GEN_CTRL       0x15c
#define   TPG_CMD_DMA_FIFO              ((1u << 1) | (1u << 2) | (3u << 16))   /* TPG on, its DMA FIFO, our pattern */
#define DSI_TEST_PATTERN_GEN_CMD_DMA_INIT_VAL 0x17c
#define DSI_TPG_DMA_FIFO_RESET          0x1ec
#define DSI_SIZE                        0x400

#define CBCR_ENABLE                     (1u << 0)
#define CBCR_OFF                        (1u << 31)
#define GDSC_POWER_ON                   (1u << 31)

static vm_offset_t dsi, gcc, dispcc;

/* (each write has reached the controller before the next line runs: a command follows its payload) */
#define HAKIOS_MMIO_SYNC
#include "mmio.h"
#include "time.h"

/*
 * May the DSI controller's registers be touched now? The display block powered, the bus clock of its
 * registers running. With MAY_ENABLE (level 2, and every command) a clock the firmware left off is
 * turned on, as the display scan does (the same two writes, and only those), and GCC's put back as it
 * was found when the display block turns out to be powered down after all. Without it (level 1, which
 * only looks) nothing is written: a clock that is off is an answer, and no register behind it is read.
 * Every command looks again: whoever else might take the clock away.
 */
static bool
dsi_reachable(bool may_enable)
{
	uint32_t clock, found;

	if (gcc == 0 || dispcc == 0 || dsi == 0) {
		return false;
	}
	found = rd(gcc + profile.gcc_disp_ahb_cbcr);
	if (!(found & CBCR_ENABLE)) {
		if (!may_enable) {
			return false;
		}
		wr(gcc + profile.gcc_disp_ahb_cbcr, found | CBCR_ENABLE);
		delay(10000);
		if (!(rd(gcc + profile.gcc_disp_ahb_cbcr) & CBCR_ENABLE)) {
			wr(gcc + profile.gcc_disp_ahb_cbcr, found);
			return false;
		}
	}
	/* (read through the clock just made sure of: the display clock controller's registers need it) */
	if (!(rd(dispcc + profile.dispcc_core_gdscr) & GDSC_POWER_ON)) {
		if (!(found & CBCR_ENABLE)) {
			wr(gcc + profile.gcc_disp_ahb_cbcr, found);
		}
		return false;
	}
	clock = rd(dispcc + profile.dispcc_ahb_cbcr);
	if (clock & CBCR_OFF) {
		if (!may_enable) {
			return false;
		}
		wr(dispcc + profile.dispcc_ahb_cbcr, clock | CBCR_ENABLE);
		delay(10000);
		if (rd(dispcc + profile.dispcc_ahb_cbcr) & CBCR_OFF) {
			return false;
		}
	}
	return true;
}

static bool
dcs_start(void)
{
	uint32_t version, control;

	gcc = ml_io_map(profile.gcc, 0x80000);
	dispcc = ml_io_map(profile.dispcc, 0x20000);   /* (popsicle: its MDSS AHB clock at 0x80c4, the GDSC at 0x9000) */
	dsi = ml_io_map(profile.dsi, DSI_SIZE);
	if (!dsi_reachable(mode >= 2)) {
		say("backlight: dcs: the display block is off or its registers have no clock%s: nothing done\n",
		    mode >= 2 ? "" : " (backlight=1 turns none on)");
		return false;
	}
	version = rd(dsi + DSI_HW_VERSION);
	control = rd(dsi + DSI_CTRL);
	say("backlight: dcs: DSI controller at %#x: version %u.%u (%#x), ctrl %#x (%s%s%s), status %#x, dma ctrl %#x, int %#x\n",
	    profile.dsi, version >> 28, version >> 16 & 0xfff, version, control, control & DSI_CTRL_ENABLE ? "on" : "OFF",
	    control & DSI_CTRL_VIDEO_MODE ? ", video" : "", control & DSI_CTRL_CMD_MODE ? ", command" : "", rd(dsi + DSI_STATUS),
	    rd(dsi + DSI_COMMAND_MODE_DMA_CTRL), rd(dsi + DSI_INT_CTRL));
	if (version >> 28 != 2 || (version >> 16 & 0xfff) < 2) {
		say("backlight: dcs: not a DSI controller of 2.2 or later (no command FIFO): nothing done\n");
		return false;
	}
	if (!(control & DSI_CTRL_ENABLE)) {
		say("backlight: dcs: the controller is off (the firmware did not leave the panel lit through it): nothing done\n");
		return false;
	}
	if (((control & DSI_CTRL_VIDEO_MODE) != 0) != profile.video_mode) {
		say("backlight: dcs: the controller runs a %s-mode panel, the profile says %s mode: going by the controller\n",
		    control & DSI_CTRL_VIDEO_MODE ? "video" : "command", profile.video_mode ? "video" : "command");
		profile.video_mode = (control & DSI_CTRL_VIDEO_MODE) != 0;
	}
	return true;
}

/* commands not sent in time, one after another, that stop the backend for the run */
#define DCS_UNSENT_MAX                  3

/* wait until `bit` of INT_CTRL is set, at most `us` microseconds */
static bool
int_wait(uint32_t bit, uint64_t us)
{
	uint64_t until = now_us() + us;

	while (!(rd(dsi + DSI_INT_CTRL) & bit)) {
		if (now_us() > until) {
			return false;
		}
		delay(20);
	}
	return true;
}

static void
int_clear(uint32_t bits)
{
	wr(dsi + DSI_INT_CTRL, (rd(dsi + DSI_INT_CTRL) & ~INT_STATUS_BITS) | bits);
}

/*
 * The DMA control and command mode as the firmware left them, taken once: a send cut off half way (the other cores stopped
 * at the run's end while this one was in dcs_send()) leaves them changed, and the next send -- the run's end's own -- is not
 * to take that for what was found and put it back so.
 */
static bool found_known, found_cmd_mode;
static uint32_t found_dma_control;

/*
 * (popsicle, 2026-11-23, our 16.5 hakios.dsi.c panel_send_dbv) boot-arg backlight_dma=1: the brightness command by command DMA from
 * memory -- {word count lo, hi, 0x39 (DCS long write), 0xc0 (last + long)}, 0x51, the level's bytes, 0xff -- with TRIG_CTRL's
 * BLOCK_DMA_WITHIN_FRAME, after STATUS's MDP-busy has cleared, the DMA control as the firmware left it. The panel follows this
 * (16.5, 2026-11-16); the controller's FIFO way below was acknowledged and the panel stayed as it was (backlight_test=1, 11-23).
 * The packet: the last page of the 32-bit memory the loader keeps (lowdma=, lowdma_mb=: the audio DSP's, not used meanwhile).
 */
#define P_DSI_STATUS0           0x008
#define P_DSI_DMA_BASE          0x048
#define P_DSI_DMA_LEN           0x04c
#define P_DSI_TRIG_CTRL         0x084
#define P_DSI_TRIG_DMA          0x090
#define P_DSI_INTR_CTRL         0x110
#define P_DMA_DONE              0x1u
#define P_TRIG_BLOCK_IN_FRAME   (1u << 12)
#define P_MDP_BUSY              (1u << 2)
static volatile uint8_t *dma_packet;
static uint64_t dma_packet_phys;
static int dma_way = -1;                /* -1 not looked at; 0 the FIFO; 1 command DMA */

static bool
dcs_dma_ready(void)
{
	uint64_t low = 0;
	uint32_t mb = 0, on = 0;

	if (dma_way >= 0) {
		return dma_way == 1;
	}
	dma_way = 0;
	if (!PE_parse_boot_argn("backlight_dma", &on, sizeof(on)) || !on) {
		return false;
	}
	if (!PE_parse_boot_argn("lowdma", &low, sizeof(low)) || low == 0 || !PE_parse_boot_argn("lowdma_mb", &mb, sizeof(mb)) || mb == 0) {
		say("backlight: dcs: backlight_dma=1 but no lowdma=/lowdma_mb=: the FIFO way\n");
		return false;
	}
	dma_packet_phys = low + (uint64_t)mb * 1024 * 1024 - PAGE_SIZE;
	dma_packet = (volatile uint8_t *)ml_io_map_wcomb((vm_offset_t)dma_packet_phys, PAGE_SIZE);
	if (dma_packet == NULL) {
		say("backlight: dcs: the packet's page at %#llx could not be mapped: the FIFO way\n", dma_packet_phys);
		return false;
	}
	wr(dsi + P_DSI_TRIG_CTRL, rd(dsi + P_DSI_TRIG_CTRL) | P_TRIG_BLOCK_IN_FRAME);
	say("backlight: dcs: by command DMA from %#llx (as on 16.5), TRIG_CTRL %#x\n", dma_packet_phys, rd(dsi + P_DSI_TRIG_CTRL));
	dma_way = 1;
	return true;
}

static bool
dcs_send_dma(uint32_t raw)
{
	volatile uint8_t *p = dma_packet;
	int waited;

	p[0] = 3; p[1] = 0; p[2] = 0x39; p[3] = 0xc0;
	p[4] = 0x51;
	if (profile.bytes == 2 && !profile.little_endian) {
		p[5] = (uint8_t)(raw >> 8); p[6] = (uint8_t)raw;
	} else if (profile.bytes == 2) {
		p[5] = (uint8_t)raw; p[6] = (uint8_t)(raw >> 8);
	} else {
		p[0] = 2; p[5] = (uint8_t)raw; p[6] = 0xff;
	}
	p[7] = 0xff;
	__asm__ volatile ("dsb sy" ::: "memory");
	for (waited = 0; waited < 40 && (rd(dsi + P_DSI_STATUS0) & P_MDP_BUSY); waited++) {
		delay(500);
	}
	wr(dsi + P_DSI_INTR_CTRL, rd(dsi + P_DSI_INTR_CTRL) | P_DMA_DONE);
	wr(dsi + P_DSI_DMA_BASE, (uint32_t)dma_packet_phys);
	wr(dsi + P_DSI_DMA_LEN, 8);
	__asm__ volatile ("dsb sy" ::: "memory");
	wr(dsi + P_DSI_TRIG_DMA, 1);
	for (waited = 0; waited < 50 && !(rd(dsi + P_DSI_INTR_CTRL) & P_DMA_DONE); waited++) {
		delay(1000);
	}
	wr(dsi + P_DSI_INTR_CTRL, rd(dsi + P_DSI_INTR_CTRL) | P_DMA_DONE);
	return waited < 50;
}

/*
 * (popsicle, 2026-12-07) Any DCS command by command DMA (the brightness packet's page, sent from the thread that sends those
 * or before it starts): 1 byte = DCS short write 0x05, 2 = 0x15 with its parameter, more = DCS long write 0x39.
 * Header {word count or data0, word count hi or data1, data type, 0x80 last | 0x40 long}, payload padded to 4 with 0xff.
 */
static bool
dcs_send_bytes(const uint8_t *bytes, unsigned count)
{
	volatile uint8_t *p;
	unsigned length;
	int waited;

	if (count == 0 || count > 64 || !dsi_reachable(true) || !dcs_dma_ready() || dma_packet == NULL) {
		return false;
	}
	p = dma_packet;         /* (hz120 kernel panicked: p was read before dcs_dma_ready() had mapped the page -- NULL) */
	if (count <= 2) {
		p[0] = bytes[0]; p[1] = count == 2 ? bytes[1] : 0; p[2] = count == 2 ? 0x15 : 0x05; p[3] = 0x80;
		length = 4;
	} else {
		p[0] = (uint8_t)count; p[1] = 0; p[2] = 0x39; p[3] = 0xc0;
		for (unsigned i = 0; i < count; i++) {
			p[4 + i] = bytes[i];
		}
		length = 4 + count;
		while (length % 4 != 0) {
			p[length++] = 0xff;
		}
	}
	__asm__ volatile ("dsb sy" ::: "memory");
	for (waited = 0; waited < 40 && (rd(dsi + P_DSI_STATUS0) & P_MDP_BUSY); waited++) {
		delay(500);
	}
	wr(dsi + P_DSI_INTR_CTRL, rd(dsi + P_DSI_INTR_CTRL) | P_DMA_DONE);
	wr(dsi + P_DSI_DMA_BASE, (uint32_t)dma_packet_phys);
	wr(dsi + P_DSI_DMA_LEN, length);
	__asm__ volatile ("dsb sy" ::: "memory");
	wr(dsi + P_DSI_TRIG_DMA, 1);
	for (waited = 0; waited < 50 && !(rd(dsi + P_DSI_INTR_CTRL) & P_DMA_DONE); waited++) {
		delay(1000);
	}
	wr(dsi + P_DSI_INTR_CTRL, rd(dsi + P_DSI_INTR_CTRL) | P_DMA_DONE);
	return waited < 50;
}

/*
 * (popsicle, 2026-12-07) The main panel's refresh: "xiaomi p2 42 02 0a prim cmd mode dsc dsi panel" (HyperOS's kernel log:
 * qcom,mdss_dsi_p2_42_02_0a_p2_prim_dsc_cmd), its qcom,mdss-dsi-timing-switch-command of timing@wqhd_normal_120hz_index_01
 * and ..._60hz_index_00 (Android DT work/dt/popsicle.dts), the same link clock for both (qcom,mdss-dsi-panel-clockrate
 * 0x47680780) and the same transfer time (7.3 ms). The two differ in 0x35 at offset 4 (01 / 00) and 0x6d (02 / 00).
 * Each entry: its length, then its bytes; 0 ends the list. fb_hz (the display driver's, default 120 since this kernel):
 * 120 switches the panel at the start and back to 60 at the run's end -- unless it already runs at 100 Hz or more, as
 * every popsicle panel seen so far does (then nothing is sent); anything else leaves the panel as UEFI left it.
 */
static const uint8_t panel_hz_120[] = {
	6, 0xf0, 0x55, 0xaa, 0x52, 0x08, 0x00,
	2, 0x6f, 0x0e, 2, 0xc0, 0x00,
	2, 0x6f, 0x08, 2, 0xb2, 0x80,
	2, 0x6f, 0xde, 2, 0xba, 0x04,
	2, 0x6f, 0x04, 2, 0x35, 0x00,
	2, 0x6f, 0x14, 2, 0x35, 0x00,
	3, 0x44, 0x0a, 0x30,
	2, 0x6d, 0x00,
	0
};
static const uint8_t panel_hz_60[] = {
	6, 0xf0, 0x55, 0xaa, 0x52, 0x08, 0x00,
	2, 0x6f, 0x0e, 2, 0xc0, 0x00,
	2, 0x6f, 0x08, 2, 0xb2, 0x80,
	2, 0x6f, 0xde, 2, 0xba, 0x04,
	2, 0x6f, 0x04, 2, 0x35, 0x01,
	2, 0x6f, 0x14, 2, 0x35, 0x00,
	3, 0x44, 0x0a, 0x30,
	2, 0x6d, 0x02,
	0
};
static bool panel_at_120;

/*
 * The main panel's interface, INTF_1 (DSI 0): Android DT qcom,mdss_mdp@9800000 qcom,sde-intf-off 0x18f000 (= Linux
 * dpu_13_0_kaanapali.h intf_1 0x18e000 from the MDP's 0x9801000). Read only: its frame counter (0x0ac) and the tear check
 * (0x280 MDP_VSYNC_SEL .. 0x2b4 AUTOREFRESH_CONFIG; SYNC_CONFIG_VSYNC bit 20 = the panel's TE drives it).
 */
#define POPSICLE_INTF1          0x0998f000u
static vm_offset_t intf1;

/* ... and returns the frames a second it counted, 0 when it could not */
static uint32_t
panel_intf_say(const char *when, uint32_t ms)
{
	uint32_t f0, f1, vsync;

	if (intf1 == 0) {
		intf1 = ml_io_map(POPSICLE_INTF1, 0x1000);
	}
	if (intf1 == 0 || !dsi_reachable(true)) {
		say("backlight: panel: interface (%s): not reachable\n", when);
		return 0;
	}
	f0 = rd(intf1 + 0x0ac);
	vsync = rd(intf1 + 0x288);
	say("backlight: panel: interface (%s): vsync sel %#x, check %#x, sync vsync %#x (TE %s, count %u), height %u, "
	    "thresh %#x, autorefresh %#x\n", when, rd(intf1 + 0x280), rd(intf1 + 0x284), vsync, vsync & (1u << 20) ? "on" : "off",
	    vsync & 0x7ffff, rd(intf1 + 0x28c), rd(intf1 + 0x29c), rd(intf1 + 0x2b4));
	delay_for_interval(ms, NSEC_PER_MSEC);
	if (!dsi_reachable(true)) {
		return 0;
	}
	f1 = rd(intf1 + 0x0ac);
	say("backlight: panel: interface (%s): %u frames in %u ms = %u Hz\n", when, f1 - f0, ms, ms ? (f1 - f0) * 1000 / ms : 0);
	return ms ? (f1 - f0) * 1000 / ms : 0;
}

/*
 * (popsicle, 2026-12-07, direct display step 1) The display pipeline as UEFI left it, read only (boot-arg dpu_probe=0: not
 * read). The MDP's registers from 0x09801000 (Android DT qcom,mdss_mdp@9800000 + 0x1000 = Linux's "mdp"), blocks and offsets
 * from Linux dpu_13_0_kaanapali.h / dpu_hw_sspp_v13.c / dpu_hw_ctl.c / dpu_hw_lm.c: CTL 0-5, the 10 source pipes (rec0 at
 * +0x1000, VIG scaler at +0x2000), the 8 mixers. Only what is in use is said. Whether a pipe's SRC0_ADDR is the framebuffer's
 * physical address (the display driver says vinfo's) tells whether the display fetches by physical address.
 */
#define POPSICLE_MDP            0x09801000u
#define POPSICLE_MDP_SIZE       0x1a0000u

static void
dpu_probe(void)
{
	static const uint32_t pipes[] = { 0x2b000, 0x34000, 0x3d000, 0x46000, 0x97000, 0xa0000, 0xa9000, 0xb2000, 0xbb000, 0xc4000 };
	static const char *const names[] = { "vig0", "vig1", "vig2", "vig3", "dma0", "dma1", "dma2", "dma3", "dma4", "dma5" };
	uint32_t on = 1;
	vm_offset_t mdp;

	(void)PE_parse_boot_argn("dpu_probe", &on, sizeof(on));
	if (!on || !dsi_reachable(true) || (mdp = ml_io_map(POPSICLE_MDP, POPSICLE_MDP_SIZE)) == 0) {
		return;
	}
	say("dpu: top: hw rev %#x, intr %#x, split %#x\n", rd(mdp + 0x0), rd(mdp + 0x10), rd(mdp + 0x2f4));
	for (unsigned c = 0; c < 6; c++) {
		vm_offset_t ctl = mdp + 0x1f000 + 0x1000 * c;
		uint32_t intf = rd(ctl + 0xf4), pipe = rd(ctl + 0x12c), fetch = rd(ctl + 0xfc);

		if (intf == 0 && pipe == 0 && fetch == 0) {
			continue;
		}
		say("dpu: ctl%u: intf active %#x, dsc %#x, fetch pipes %#x, pipes %#x, layers %#x, flush %#x, 0x00-0x14 %#x %#x %#x %#x "
		    "%#x %#x\n", c, intf, rd(ctl + 0xe8), fetch, pipe, rd(ctl + 0x130), rd(ctl + 0x18), rd(ctl + 0x0), rd(ctl + 0x4),
		    rd(ctl + 0x8), rd(ctl + 0xc), rd(ctl + 0x10), rd(ctl + 0x14));
	}
	for (unsigned p = 0; p < sizeof(pipes) / sizeof(pipes[0]); p++) {
		vm_offset_t cmn = mdp + pipes[p], rec = cmn + 0x1000;
		uint32_t size = rd(rec + 0x14), addr = rd(rec + 0x4c);

		if (size == 0 && addr == 0) {
			continue;
		}
		say("dpu: %s: format %#x unpack %#x op %#x img %#x src %#x at %#x out %#x at %#x src0 %#x ystride %#x current %#x; "
		    "multirec %#x addr config %#x\n", names[p], rd(rec + 0x0), rd(rec + 0x4), rd(rec + 0x8), rd(rec + 0x10), size,
		    rd(rec + 0x18), rd(rec + 0x1c), rd(rec + 0x20), addr, rd(rec + 0x5c), rd(rec + 0x64), rd(cmn + 0x10), rd(cmn + 0x14));
		if (p < 4) {
			vm_offset_t s = cmn + 0x2000;

			say("dpu: %s scaler: %#x %#x %#x %#x %#x %#x %#x %#x %#x %#x %#x %#x\n", names[p], rd(s + 0x0), rd(s + 0x4),
			    rd(s + 0x8), rd(s + 0xc), rd(s + 0x10), rd(s + 0x14), rd(s + 0x18), rd(s + 0x1c), rd(s + 0x20), rd(s + 0x24),
			    rd(s + 0x28), rd(s + 0x2c));
		}
	}
	/*
	 * The display's streams in the SoC's SMMU (Android DT: apps_smmu 0x800 mask 0x2 = 0x800/0x802, 0x801 secure; its
	 * iommu-addresses keep IOVA 0xfc800000 + 0x2b00000 = the splash memory 1:1). Which match group, which bank, the bank's
	 * registers, and the walk of the panel's address and of the top of 4 GB through its tables. Read only.
	 */
	{
		vm_offset_t smmu = ml_io_map(0x15000000UL, 0x2000);
		uint32_t groups = rd(smmu + 0x20) & 0xff, banks = rd(smmu + 0x24) & 0xff;

		say("dpu: smmu: sCR0 %#x, %u groups, %u banks, IDR1 %#x\n", rd(smmu + 0x0), groups, banks, rd(smmu + 0x24));
		for (uint32_t n = 0; n < groups; n++) {
			uint32_t smr = rd(smmu + 0x800 + 4 * n), s2cr = rd(smmu + 0xc00 + 4 * n), id = smr & 0x7fff, mask = smr >> 16 & 0x7fff;

			if (!(smr >> 31) || ((id ^ 0x800) & ~mask & 0x7ffc) != 0) {
				continue;
			}
			say("dpu: smmu: group %u: SMR %#x (stream %#x mask %#x), S2CR %#x (type %u, bank %u)\n", n, smr, id, mask, s2cr,
			    s2cr >> 16 & 3, s2cr & 0xff);
			if ((s2cr >> 16 & 3) == 0 && (s2cr & 0xff) < banks) {
				uint32_t b = s2cr & 0xff;
				vm_offset_t cb = ml_io_map(0x15000000UL + (128 + b) * 0x1000UL, 0x1000);
				uint64_t ttbr = (uint64_t)rd(cb + 0x24) << 32 | rd(cb + 0x20);
				uint32_t tcr = rd(cb + 0x30);
				static const uint64_t look[] = { 0xfc800000ull, 0xfd3f0400ull, 0x80000000ull, 0x10000000ull };

				say("dpu: smmu: bank %u: CBAR %#x, CBA2R %#x, SCTLR %#x, TCR %#x, TCR2 %#x, TTBR0 %#llx, MAIR0 %#x, FSR %#x\n", b,
				    rd(smmu + 0x1000 + 4 * b), rd(smmu + 0x1800 + 4 * b), rd(cb + 0x0), tcr, rd(cb + 0x10), ttbr, rd(cb + 0x38),
				    rd(cb + 0x58));
				/* the walk, 4 KB granule, from level 1 (T0SZ 25..33: 39 to 31 bits of IOVA) */
				for (unsigned k = 0; k < sizeof(look) / sizeof(look[0]) && (tcr & 0x3f) >= 25 && (tcr & 0x3f) <= 33 &&
				    (tcr >> 14 & 3) == 0 && (ttbr & 0xfffffffff000ull) != 0; k++) {
					uint64_t table = ttbr & 0xfffffffff000ull, entry = 0;
					int level;

					for (level = 1; level <= 3; level++) {
						vm_offset_t t = ml_io_map(table & ~0xfffull, 0x1000);
						unsigned index = (unsigned)(look[k] >> (39 - 9 * level) & 0x1ff);

						entry = (uint64_t)rd(t + 8 * index + 4) << 32 | rd(t + 8 * index);
						if ((entry & 3) != 3 || level == 3) {
							break;
						}
						table = entry & 0xfffffffff000ull;
					}
					say("dpu: smmu: IOVA %#llx: level %d entry %#llx (table at %#llx)\n", look[k], level, entry, table);
				}
			}
		}
	}
	for (unsigned m = 0; m < 8; m++) {
		vm_offset_t lm = mdp + 0x103000 + 0x8000 * m;
		uint32_t out = rd(lm + 0x4);

		if (out == 0) {
			continue;
		}
		say("dpu: lm%u: op %#x out %#x bg sel %#x; stages fg sel %#x %#x %#x %#x, blend op %#x %#x\n", m, rd(lm + 0x0), out,
		    rd(lm + 0x14), rd(lm + 0x40 + 0x4), rd(lm + 0x70 + 0x4), rd(lm + 0xa0 + 0x4), rd(lm + 0xd0 + 0x4), rd(lm + 0x40),
		    rd(lm + 0x70));
	}
}

/*
 * ---- direct display (popsicle, 2026-12-07, boot-arg fb_direct=1) -------------------------------------------------------
 * The main screen's two source pipes (VIG0 left half, VIG1 right half, each 600 x 2608 into LM0/LM1 -> DSC -> INTF_1, CTL0)
 * read iOS's frame themselves and scale it with their QSEED3 scalers, instead of the CPU copying and scaling every frame into
 * UEFI's framebuffer (0xfc800000). The pipes take 32-bit addresses and the kernel's memory is all above 4 GB, so the display's
 * own SMMU context (bank 2: streams 0x800/0x802, left by UEFI with translation off) is given tables of ours: the low 4 GB 1:1
 * (UEFI's framebuffers, the rear panel's among them, keep working while it is switched on) except DD_IOVA_BASE.., where up to
 * DD_SLOTS frames are mapped page by page. Every step that the hardware might refuse is read back; on anything unexpected the
 * display driver goes on copying, as before.
 */
#include <vm/vm_kern.h>
#include <vm/vm_kern_xnu.h>
extern uint64_t kvtophys(vm_offset_t va);

#define DD_SMMU_PHYS            0x15000000UL
#define DD_IOVA_BASE            0x10000000ull   /* (MMIO in physical terms: nothing of the display's is there) */
#define DD_SLOT_TABLES          4               /* level-3 tables (2 MB each) a slot */
#define DD_SLOT_BYTES           (DD_SLOT_TABLES * 0x200000u)
#define DD_SLOTS                6
#define DD_TABLES               (2 + DD_SLOTS * DD_SLOT_TABLES)
#define DD_VIG0                 0x2b000u
#define DD_VIG1                 0x34000u
#define DD_REC                  0x1000u
#define DD_SCALER               0x2000u
#define DD_CTL0                 0x1f000u
#define DD_PANEL_W              1200u
#define DD_PANEL_H              2608u
/* entry bits: AttrIndx 0 (MAIR0 attribute 0, normal uncached), AP 01 read/write, inner shareable, access flag */
#define DD_ATTR                 (1ull << 6 | 3ull << 8 | 1ull << 10)

static struct {
	bool tried, ready, showing;
	vm_offset_t mdp, smmu, cb;
	uint32_t bank;
	vm_offset_t tables;                     /* DD_TABLES 4 KB tables, cached, cleaned after writing */
	uint64_t table_pa[DD_TABLES];
	struct {
		const void *key;                /* the frame's first byte in the kernel */
		uint32_t bytes;
		uint64_t used;                  /* when last shown (for taking the oldest) */
	} slot[DD_SLOTS];
	uint32_t saved[2][12];                  /* UEFI's VIG0/VIG1: src size, src xy, src0, ystride, scaler op, steps h, v, img size;
	                                         * (12-10) pixel ext LR, preload, scaler input size Y, UV */
	uint32_t shown, latched, kicked, remaps, unlatched;
} dd;

static volatile uint64_t *
dd_table(unsigned n)
{
	return (volatile uint64_t *)(dd.tables + 0x1000 * (vm_offset_t)n);
}

static void
dd_clean(const volatile void *from, size_t bytes)
{
	for (uintptr_t line = (uintptr_t)from & ~(uintptr_t)63; line < (uintptr_t)from + bytes; line += 64) {
		__asm__ volatile ("dc cvac, %0" : : "r" (line) : "memory");
	}
	__asm__ volatile ("dsb sy" ::: "memory");
}

static void
dd_tlb_flush(void)
{
	wr(dd.cb + 0x618, 0);                   /* TLBIALL */
	wr(dd.cb + 0x7f0, 0);                   /* TLBSYNC */
	for (int i = 0; i < 1000 && (rd(dd.cb + 0x7f4) & 1); i++) {
		delay(10);
	}
}

/* the display's bank given our tables; false (and nothing changed) if it is not as the probe saw it or refuses them */
static bool
dd_setup(void)
{
	uint32_t groups, banks, group = ~0u, sctlr;

	dd.tried = true;
	if (!dsi_reachable(true) || (dd.mdp = ml_io_map(POPSICLE_MDP, POPSICLE_MDP_SIZE)) == 0 ||
	    (dd.smmu = ml_io_map(DD_SMMU_PHYS, 0x2000)) == 0) {
		say("dd: no registers\n");
		return false;
	}
	groups = rd(dd.smmu + 0x20) & 0xff;
	banks = rd(dd.smmu + 0x24) & 0xff;
	for (uint32_t n = 0; n < groups && group == ~0u; n++) {
		uint32_t smr = rd(dd.smmu + 0x800 + 4 * n);

		if ((smr >> 31) && (smr & 0x7fff) == 0x800) {
			group = n;
		}
	}
	if (group == ~0u || (rd(dd.smmu + 0xc00 + 4 * group) >> 16 & 3) != 0 || (rd(dd.smmu + 0xc00 + 4 * group) & 0xff) >= banks) {
		say("dd: the display's stream 0x800 has no translating bank (group %#x)\n", group);
		return false;
	}
	dd.bank = rd(dd.smmu + 0xc00 + 4 * group) & 0xff;
	dd.cb = ml_io_map(DD_SMMU_PHYS + (128 + dd.bank) * 0x1000UL, 0x1000);
	sctlr = rd(dd.cb + 0x0);
	if ((rd(dd.smmu + 0x1000 + 4 * dd.bank) >> 16 & 3) != 1 || (sctlr & 1) != 0) {
		say("dd: bank %u: CBAR %#x SCTLR %#x, not the stage-1 bank with translation off that was expected\n", dd.bank,
		    rd(dd.smmu + 0x1000 + 4 * dd.bank), sctlr);
		return false;
	}
	if (kmem_alloc(kernel_map, &dd.tables, DD_TABLES * 0x1000, KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		say("dd: no memory for the tables\n");
		return false;
	}
	for (unsigned n = 0; n < DD_TABLES; n++) {
		dd.table_pa[n] = kvtophys(dd.tables + 0x1000 * (vm_offset_t)n);
	}
	/* level 1: 0-1 GB through the level-2 table, 1-4 GB 1:1 in 1 GB blocks */
	dd_table(0)[0] = dd.table_pa[1] | 3;
	for (uint64_t g = 1; g < 4; g++) {
		dd_table(0)[g] = g << 30 | DD_ATTR | 1;
	}
	/* level 2: 2 MB blocks 1:1, but the slots' through their level-3 tables (empty until a frame is mapped) */
	for (uint64_t m = 0; m < 512; m++) {
		uint64_t iova = m << 21;

		if (iova >= DD_IOVA_BASE && iova < DD_IOVA_BASE + (uint64_t)DD_SLOTS * DD_SLOT_BYTES) {
			dd_table(1)[m] = dd.table_pa[2 + ((iova - DD_IOVA_BASE) >> 21)] | 3;
		} else {
			dd_table(1)[m] = iova | DD_ATTR | 1;
		}
	}
	dd_clean((const void *)dd.tables, DD_TABLES * 0x1000);

	wr(dd.cb + 0x10, 7u << 15 | 2);         /* TCR2: 40-bit output */
	wr(dd.cb + 0x20, (uint32_t)dd.table_pa[0]);
	wr(dd.cb + 0x24, (uint32_t)(dd.table_pa[0] >> 32));
	wr(dd.cb + 0x30, 32 | 1u << 23);        /* TCR: T0SZ 32 (4 GB), 4 KB granule, walks uncached, no TTBR1 */
	wr(dd.cb + 0x38, 0x44);                 /* MAIR0 attribute 0: normal uncached */
	wr(dd.cb + 0x58, 0xffffffff);
	__asm__ volatile ("dsb sy" ::: "memory");
	if (((uint64_t)rd(dd.cb + 0x24) << 32 | rd(dd.cb + 0x20)) != dd.table_pa[0] || rd(dd.cb + 0x30) != (32 | 1u << 23)) {
		say("dd: bank %u refused our tables (TTBR0 %#x%08x, TCR %#x): left as it was\n", dd.bank, rd(dd.cb + 0x24),
		    rd(dd.cb + 0x20), rd(dd.cb + 0x30));
		return false;
	}
	dd_tlb_flush();
	/* on: translation, TEX remap, access flag, faults reported and terminated (not stalled: a stalled fetch hangs the pipe) */
	wr(dd.cb + 0x0, 1u << 0 | 1u << 1 | 1u << 2 | 1u << 5 | 1u << 6);
	__asm__ volatile ("dsb sy" ::: "memory");
	delay(40000);                           /* a few frames of the panel through the tables */
	say("dd: bank %u on (SCTLR %#x was %#x), tables at %#llx; after 40 ms: FSR %#x FAR %#x%08x; INTF_1 frames go on: "
	    "line %#x\n", dd.bank, rd(dd.cb + 0x0), sctlr, dd.table_pa[0], rd(dd.cb + 0x58), rd(dd.cb + 0x64), rd(dd.cb + 0x60),
	    rd(dd.mdp + 0x18e000 + 0xb0));
	if ((rd(dd.cb + 0x0) & 1) == 0 || (rd(dd.cb + 0x58) & 0x1fe) != 0) {
		wr(dd.cb + 0x0, sctlr);
		say("dd: translation not taken or faulted: bank back as it was\n");
		return false;
	}
	for (unsigned p = 0; p < 2; p++) {
		vm_offset_t vig = dd.mdp + (p ? DD_VIG1 : DD_VIG0), rec = vig + DD_REC, sc = vig + DD_SCALER;

		dd.saved[p][0] = rd(rec + 0x14);
		dd.saved[p][1] = rd(rec + 0x18);
		dd.saved[p][2] = rd(rec + 0x4c);
		dd.saved[p][3] = rd(rec + 0x5c);
		dd.saved[p][4] = rd(sc + 0x04);
		dd.saved[p][5] = rd(sc + 0x10);
		dd.saved[p][6] = rd(sc + 0x14);
		dd.saved[p][7] = rd(rec + 0x10);
		dd.saved[p][8] = rd(rec + 0x24);
		dd.saved[p][9] = rd(sc + 0x20);
		dd.saved[p][10] = rd(sc + 0x40);
		dd.saved[p][11] = rd(sc + 0x44);
	}
	dd.ready = true;
	return true;
}

/* the frame's pages into a slot (the one it had, or the oldest); its IOVA, 0 if it cannot be */
static uint64_t
dd_map(const void *pixels, uint32_t bytes)
{
	uint64_t now = mach_absolute_time(), iova;
	unsigned s = DD_SLOTS, oldest = 0;
	uintptr_t first = (uintptr_t)pixels & ~(uintptr_t)0xfff;
	uint32_t pages = (uint32_t)(((uintptr_t)pixels + bytes - first + 0xfff) >> 12);
	bool changed = false;

	if (pages > DD_SLOT_BYTES >> 12) {
		return 0;
	}
	for (unsigned i = 0; i < DD_SLOTS; i++) {
		if (dd.slot[i].key == pixels && dd.slot[i].bytes == bytes) {
			s = i;
		}
		if (dd.slot[i].used < dd.slot[oldest].used) {
			oldest = i;
		}
	}
	if (s == DD_SLOTS) {
		s = oldest;
		dd.slot[s].key = pixels;
		dd.slot[s].bytes = bytes;
		dd.remaps++;
	}
	dd.slot[s].used = now;
	/* every page looked up again each time: memory freed and given to a new frame at the same address has other pages */
	for (uint32_t p = 0; p < pages; p++) {
		uint64_t pa = kvtophys((vm_offset_t)(first + ((uintptr_t)p << 12)));
		volatile uint64_t *entry = &dd_table(2 + s * DD_SLOT_TABLES + p / 512)[p % 512];
		uint64_t want = pa != 0 ? (pa & ~0xfffull) | DD_ATTR | 3 : 0;

		if (pa == 0) {
			return 0;
		}
		if (*entry != want) {
			*entry = want;
			changed = true;
		}
	}
	if (changed) {
		dd_clean((const void *)dd_table(2 + s * DD_SLOT_TABLES), DD_SLOT_TABLES * 0x1000);
		dd_tlb_flush();
	}
	iova = DD_IOVA_BASE + (uint64_t)s * DD_SLOT_BYTES + ((uintptr_t)pixels & 0xfff);
	return iova;
}

/* written into the pipes; then the flush, and the wait until the hardware has taken it (the next frame it starts) */
static bool
dd_flush_wait(void)
{
	vm_offset_t ctl = dd.mdp + DD_CTL0;

	wr(ctl + 0x18, 1u << 0 | 1u << 1 | 1u << 17);
	for (int us = 0; us < 25000; us += 100) {
		if ((rd(ctl + 0x18) & 3) == 0) {
			dd.latched++;
			return true;
		}
		delay(100);
	}
	wr(ctl + 0x1c, 1);                      /* CTL_START, in case autorefresh does not take a flush by itself */
	dd.kicked++;
	for (int us = 0; us < 25000; us += 100) {
		if ((rd(ctl + 0x18) & 3) == 0) {
			dd.latched++;
			return true;
		}
		delay(100);
	}
	dd.unlatched++;
	return false;
}

/* (2026-12-10) the middle's variant (hakios_dd_show); ~0u until the first frame reads dd_seam */
static volatile uint32_t dd_variant = ~0u;

/* (2026-12-10) volume down pressed (board/buttons.c): with dd_seam_keys=1, the next variant of the middle, from the next frame */
void hakios_dd_seam_key(void);
void
hakios_dd_seam_key(void)
{
	static uint32_t keys = ~0u;

	if (keys == ~0u) {
		keys = 0;
		(void)PE_parse_boot_argn("dd_seam_keys", &keys, sizeof(keys));
	}
	if (keys == 0 || dd_variant == ~0u) {
		return;
	}
	/* (seam2 boot 12-10: variant 2, the right pipe's pixel extension, stopped the display taking flushes for good, and
	 * nothing after it brought it back: 2 and 3 are skipped) 1 -> 4 -> 6 -> 7 -> 8 -> 9 -> 5 -> 0 -> 1 */
	dd_variant = dd_variant == 1 ? 4 : dd_variant == 4 ? 6 : dd_variant >= 6 && dd_variant < 9 ? dd_variant + 1 :
	    dd_variant == 9 ? 5 : dd_variant == 5 ? 0 : 1;
	say("dd: the middle: variant %u now (volume down)\n", dd_variant);
}

/*
 * A frame of WIDTH x HEIGHT 32-bit pixels (BGRA, rows STRIDE bytes apart) on the whole panel, scaled by the display.
 * True once the display reads it; false = nothing changed (copy it, as before).
 */
bool
hakios_dd_show(const void *pixels, uint32_t width, uint32_t height, uint32_t stride)
{
	static uint32_t on = ~0u;
	uint64_t iova;
	uint32_t half = width / 2;

	if (on == ~0u) {
		on = 1;                 /* (default since kernel.dd2-1207, owner OK'd 12-07) */
		(void)PE_parse_boot_argn("fb_direct", &on, sizeof(on));
		if (profile.board == NULL || strcmp(profile.board, "popsicle") != 0) {
			on = 0;
		}
	}
	/*
	 * (2026-12-10, the line down the middle: owner 12-09 "a vertical line of displaced or blurred pixels", since ~12-08)
	 * Each pipe scales its half alone; a bilinear column at the middle needs a source column of the other half, which the
	 * pipe does not fetch (880 wide, step 0.733: the left's panel column 599 is source ~439.1-439.3, the right's column 0
	 * ~439.9-440.0 by the scaler's convention). The variants (dd_seam=N; with dd_seam_keys=1 VOLUME DOWN steps to the next,
	 * 0..5, at the next frame), all with the left pipe as in 1 but 0 and 5:
	 *   0  as before 12-10: each pipe its half alone
	 *   1  the left pipe fetches DD_SEAM_MORE columns past the middle (src size and scaler input wider; place, steps same)
	 *   2  1 + the right pipe's pixel extension fetches DD_SEAM_MORE columns left of it, its scaler input that much wider,
	 *      the preload as many more (if the preload is the scaler's whole-pixel start, the half stays in place)
	 *   3  2 without the preload change
	 *   4  1 + the right pipe's source rectangle DD_SEAM_MORE columns further left (wider by as many), preload as many more
	 *   5  no direct display: the CPU's copy into UEFI's framebuffer (pipes unscaled): is the line in the display's scaling
	 *      at all?
	 *   6-9 (2026-12-14) 4 + the right pipe's horizontal start phase moved by +1/8, +1/4, -1/8, -1/4 of a source column
	 *      (the scaler's phase init, 21 fraction bits; a negative one as a column less of preload and 1 - the fraction).
	 *      The owner's eyes on 12-14: 1 a line, 4 "almost gone, very thin", 5 gone -- the line is the scaling's, and what
	 *      is left after 4 is a fraction of a column between the halves' grids. Then 6 better than 4, and 7, 8 and 9 the
	 *      best, alike ("almost gone"): 7 is the default since (the right half started a quarter of a column on, its
	 *      preload as 4's). What is left is not the phase: the scaler's edge (pixel extension) is the next suspect.
	 */
	if (dd_variant == ~0u) {
		dd_variant = 7;         /* (2026-12-14: was 1) */
		(void)PE_parse_boot_argn("dd_seam", &dd_variant, sizeof(dd_variant));
		dd_variant = dd_variant > 9 || dd_variant == 2 || dd_variant == 3 ? 7 : dd_variant;     /* (2, 3: they hang it) */
		say("dd: the middle: variant %u (dd_seam; dd_seam_keys=1: volume down steps)\n", dd_variant);
	}
	const uint32_t seam = dd_variant;
	if (!on || seam == 5 || (!dd.ready && dd.tried) || width < 2 || (width & 1) || height == 0 || width > DD_PANEL_W ||
	    height > DD_PANEL_H || stride < width * 4) {
		return false;
	}
	if (!dd.ready && !dd_setup()) {
		return false;
	}
	if ((iova = dd_map(pixels, stride * (height - 1) + width * 4)) == 0 || (iova >> 32) != 0) {
		return false;
	}
#define DD_SEAM_MORE 2u
	for (unsigned p = 0; p < 2; p++) {
		vm_offset_t vig = dd.mdp + (p ? DD_VIG1 : DD_VIG0), rec = vig + DD_REC, sc = vig + DD_SCALER;
		uint32_t step_h = (uint32_t)(((uint64_t)half << 21) / (DD_PANEL_W / 2));
		uint32_t step_v = (uint32_t)(((uint64_t)height << 21) / DD_PANEL_H);
		uint32_t fetch = half;                          /* the columns this pipe's rectangle holds */
		uint32_t x = p ? half : 0;                      /* where it starts */
		uint32_t input = half;                          /* the scaler's input columns */
		uint32_t ext = 0;                               /* SW_PIX_EXT_LR */
		uint32_t preload_x = 4;                         /* Linux's default */
		uint32_t phase_x = 0;                           /* the start phase, 21 fraction bits (12-14: variants 6-9) */
		const bool room = half >= DD_SEAM_MORE && half + DD_SEAM_MORE <= width;

		if (p == 0 && seam >= 1 && room) {
			fetch = input = half + DD_SEAM_MORE;
		}
		if (p == 1 && (seam == 2 || seam == 3) && room) {
			ext = DD_SEAM_MORE << 8;                /* left fetch */
			input = half + DD_SEAM_MORE;
			preload_x += seam == 2 ? DD_SEAM_MORE : 0;
		}
		if (p == 1 && (seam == 4 || seam >= 6) && room) {
			x = half - DD_SEAM_MORE;
			fetch = input = half + DD_SEAM_MORE;
			preload_x += DD_SEAM_MORE;
			/* (12-14) 6 +1/8, 7 +1/4, 8 -1/8, 9 -1/4 of a source column */
			if (seam == 6 || seam == 7) {
				phase_x = (1u << 21) / (seam == 6 ? 8 : 4);
			} else if (seam == 8 || seam == 9) {
				preload_x -= 1;
				phase_x = (1u << 21) - (1u << 21) / (seam == 8 ? 8 : 4);
			}
		}
		wr(rec + 0x10, height << 16 | width);           /* the whole image */
		wr(rec + 0x14, height << 16 | fetch);           /* this pipe's half of it ... */
		wr(rec + 0x18, x);
		wr(rec + 0x24, ext);
		wr(rec + 0x28, 0);
		wr(rec + 0x4c, (uint32_t)iova);
		wr(rec + 0x5c, stride);
		/* ... scaled to its 600 x 2608 (out size and place as UEFI left them): bilinear, no tables needed */
		wr(sc + 0x90, phase_x & 0x1fffff);              /* phase init: Y (RGB) horizontal, vertical, UV horizontal, vertical */
		wr(sc + 0x94, 0);
		wr(sc + 0x98, phase_x & 0x1fffff);
		wr(sc + 0x9c, 0);
		wr(sc + 0x10, step_h);
		wr(sc + 0x14, step_v);
		wr(sc + 0x18, step_h);
		wr(sc + 0x1c, step_v);
		wr(sc + 0x20, preload_x | 3u << 8 | preload_x << 16 | 3u << 24);       /* preload (Linux's defaults: 4, 3) */
		wr(sc + 0x40, height << 16 | input);
		wr(sc + 0x44, height << 16 | input);
		wr(sc + 0x48, DD_PANEL_H << 16 | DD_PANEL_W / 2);
		/* on, RGB bilinear, blend, not DX, alpha bilinear */
		wr(sc + 0x04, 1u | 3u << 16 | 1u << 31 | 1u << 14 | 1u << 10 | 1u << 29);
	}
	__asm__ volatile ("dsb sy" ::: "memory");
	if (!dd_flush_wait()) {
		if (dd.unlatched == 1) {
			say("dd: a flush was not taken within 50 ms (kicked %u)\n", dd.kicked);
		}
	}
	dd.shown++;
	if (!dd.showing || (dd.shown & 1023) == 1) {
		say("dd: showing %ux%u (%u bytes a row) at IOVA %#llx; %u frames: %u taken, %u needed a start, %u not taken, %u slot "
		    "changes; FSR %#x\n", width, height, stride, iova, dd.shown, dd.latched, dd.kicked, dd.unlatched, dd.remaps,
		    rd(dd.cb + 0x58));
	}
	dd.showing = true;
	return true;
}

/* the pipes back on UEFI's framebuffer, as it left them (the display driver draws into it again) */
void
hakios_dd_off(void)
{
	if (!dd.ready || !dd.showing) {
		return;
	}
	for (unsigned p = 0; p < 2; p++) {
		vm_offset_t vig = dd.mdp + (p ? DD_VIG1 : DD_VIG0), rec = vig + DD_REC, sc = vig + DD_SCALER;

		wr(rec + 0x10, dd.saved[p][7]);
		wr(rec + 0x14, dd.saved[p][0]);
		wr(rec + 0x18, dd.saved[p][1]);
		wr(rec + 0x4c, dd.saved[p][2]);
		wr(rec + 0x5c, dd.saved[p][3]);
		wr(sc + 0x10, dd.saved[p][5]);
		wr(sc + 0x14, dd.saved[p][6]);
		wr(sc + 0x18, dd.saved[p][5]);
		wr(sc + 0x1c, dd.saved[p][6]);
		wr(rec + 0x24, dd.saved[p][8]);
		wr(sc + 0x20, dd.saved[p][9]);
		wr(sc + 0x40, dd.saved[p][10]);
		wr(sc + 0x44, dd.saved[p][11]);
		wr(sc + 0x04, dd.saved[p][4]);
	}
	__asm__ volatile ("dsb sy" ::: "memory");
	(void)dd_flush_wait();
	dd.showing = false;
	say("dd: back on the framebuffer after %u frames\n", dd.shown);
}

static bool
panel_switch(const uint8_t *list, const char *what)
{
	unsigned sent = 0, all = 0;

	for (const uint8_t *e = list; *e != 0; e += 1 + *e) {
		all++;
		sent += dcs_send_bytes(e + 1, *e);
	}
	say("backlight: panel: %s: %u of %u commands sent\n", what, sent, all);
	return sent == all;
}

static bool
dcs_send(uint32_t raw)
{
	uint32_t words[4], length = 0, control, dma_control;
	unsigned n = bl_dcs_brightness_words(raw, profile.bytes, profile.little_endian, 0, words, &length);
	bool sent, error;
	uint64_t began = now_us();

	/* (`broken' is the caller's to look at: the run's end tries once more even so) */
	if (n == 0 || !dsi_reachable(true)) {
		return false;
	}
	if (dcs_dma_ready()) {
		return dcs_send_dma(raw);
	}
	control = rd(dsi + DSI_CTRL);
	if (!(control & DSI_CTRL_ENABLE)) {
		say("backlight: dcs: the controller has been switched off: no more commands this run\n");
		broken = true;
		return false;
	}
	if (profile.video_mode) {
		/* between two frames: the end of one, then the command in the blanking after it */
		int_clear(INT_VIDEO_DONE);
		(void)int_wait(INT_VIDEO_DONE, 40000);
	} else {
		/* not while a frame is on its way to a command-mode panel (about half of every frame) */
		uint64_t until = now_us() + 20000;

		while ((rd(dsi + DSI_STATUS) & DSI_STATUS_CMD_MDP_BUSY) && now_us() < until) {
			delay(50);
		}
	}
	if (!found_known) {
		found_dma_control = rd(dsi + DSI_COMMAND_MODE_DMA_CTRL);
		found_cmd_mode = (control & DSI_CTRL_CMD_MODE) != 0;
		found_known = true;
	}
	if (!found_cmd_mode) {
		wr(dsi + DSI_CTRL, control | DSI_CTRL_CMD_MODE);       /* (Linux's driver does the same for a video panel) */
	}
	/*
	 * The error bit too: it stays set until it is cleared, and one the firmware left (or a command of
	 * long ago) would otherwise be taken for this command's.
	 */
	int_clear(INT_CMD_DMA_DONE | INT_ERROR);
	/* (an empty FIFO to begin with: a send cut off half way may have left words of its own in it) */
	wr(dsi + DSI_TEST_PATTERN_GEN_CTRL, 0);
	wr(dsi + DSI_TPG_DMA_FIFO_RESET, 1);
	delay(1);
	wr(dsi + DSI_TPG_DMA_FIFO_RESET, 0);
	/* the command into the FIFO, then the length, embedded mode, high speed, this controller alone, and go */
	wr(dsi + DSI_TEST_PATTERN_GEN_CTRL, TPG_CMD_DMA_FIFO);
	for (unsigned i = 0; i < n; i++) {
		wr(dsi + DSI_TEST_PATTERN_GEN_CMD_DMA_INIT_VAL, words[i]);
	}
	dma_control = found_dma_control;
	wr(dsi + DSI_COMMAND_MODE_DMA_CTRL, (dma_control & ~(DMA_CTRL_BROADCAST | DMA_CTRL_LOW_POWER)) | DMA_CTRL_EMBEDDED);
	wr(dsi + DSI_DMA_CMD_LENGTH, length);
	wr(dsi + DSI_CMD_MODE_DMA_SW_TRIGGER, 1);
	sent = int_wait(INT_CMD_DMA_DONE, 20000);
	/* the FIFO emptied and the pattern generator off, as after every command of Linux's */
	wr(dsi + DSI_TEST_PATTERN_GEN_CTRL, 0);
	wr(dsi + DSI_TPG_DMA_FIFO_RESET, 1);
	delay(1);
	wr(dsi + DSI_TPG_DMA_FIFO_RESET, 0);
	wr(dsi + DSI_COMMAND_MODE_DMA_CTRL, dma_control);
	if (!found_cmd_mode) {
		wr(dsi + DSI_CTRL, rd(dsi + DSI_CTRL) & ~DSI_CTRL_CMD_MODE);
	}
	int_clear(INT_CMD_DMA_DONE);
	if (!sent) {
		/* (one may be lost to a moment's trouble; more in a row and the controller is not listening) */
		broken = broken || ++unsent >= DCS_UNSENT_MAX;
		say("backlight: dcs: brightness %u NOT SENT in 20 ms (int %#x, status %#x)%s\n", raw, rd(dsi + DSI_INT_CTRL),
		    rd(dsi + DSI_STATUS), broken ? ": no more commands this run" : "");
		return false;
	}
	unsent = 0;
	/* said once, not again for every command after it while the controller keeps saying it */
	error = (rd(dsi + DSI_INT_CTRL) & INT_ERROR) != 0;
	if (error && !error_said) {
		say("backlight: dcs: the controller reports an error after brightness %u (int %#x)\n", raw, rd(dsi + DSI_INT_CTRL));
	}
	error_said = error;
	(void)began;
	return true;
}

/* ---- the light, followed ------------------------------------------------------------------------- */

/* the light at `level': false when the panel could not be told (then it is to be tried again) */
static bool
apply(uint32_t level)
{
	shown_level = level;
	switch (profile.backend) {
	case BL_DCS: {
		uint32_t raw = bl_level_to_raw(level, profile.raw_min, profile.raw_max);

		if (raw == shown_raw) {
			break;
		}
		if (broken || !dcs_send(raw)) {
			return false;
		}
		shown_raw = raw;
		{
			/* (popsicle, 2026-11-23) what reaches the panel: the first 40 sends, then one in 50 */
			static uint32_t sends;

			if (++sends <= 40 || sends % 50 == 0) {
				say("backlight: dcs: level %u -> raw %u sent (%u sends)\n", level, raw, sends);
			}
		}
		break;
	}
	case BL_SOFT: {
		uint32_t dim = bl_level_to_dim(level, soft_floor);

		if (dim != soft_dim) {
			soft_dim = dim;
			if (soft_redraw != NULL) {
				soft_redraw();
			}
		}
		break;
	}
	default:
		break;
	}
	return true;
}

/*
 * The display off: the panel dark (a DSI panel at brightness 0: black, and back at once; the software light:
 * every pixel black). Not the panel's display-off command, which would need its power-on sequence again.
 * False, as apply()'s, when the panel could not be told.
 */
static bool
apply_dark(void)
{
	shown_level = 0;
	switch (profile.backend) {
	case BL_DCS:
		if (shown_raw == 0) {
			break;
		}
		if (broken || !dcs_send(0)) {
			return false;
		}
		shown_raw = 0;
		break;
	case BL_SOFT:
		if (soft_dim != 0) {
			soft_dim = 0;
			if (soft_redraw != NULL) {
				soft_redraw();
			}
		}
		break;
	default:
		break;
	}
	return true;
}

/* dimmed (the idle timer's first step, or Darwin's dimmed display mode): at most this */
#define BL_DIMMED_MAX   150

#define TICK_MS         50

static void
bl_thread(__unused void *argument, __unused wait_result_t result)
{
	uint32_t now = user_level << 10;        /* in 1024ths of a level */
	uint32_t reference_mlx = ambient_mlx, target = automatic ? bl_auto_target(ambient_mlx, auto_offset) : user_level;
	bool dark = false;
	bool behind = !apply(user_level);       /* the panel not told what `now' is: to be tried again */

	for (;;) {
		/*
		 * What the sysctls and the other drivers set, each read once a turn: one that changes in the
		 * middle of a turn is not seen as two different things in it (the change pokes the thread,
		 * and the next turn sees it).
		 */
		uint32_t seen = pokes, on = power, cap = thermal_cap, lux = ambient_mlx, goal, want;
		bool by_hand = automatic == 0;

		want = by_hand ? user_level : bl_auto_target(lux, auto_offset);
		if (on == 0) {
			/* dark once the panel was told; until then tried again every tick (no use once broken) */
			if (!dark) {
				dark = apply_dark();
			}
			behind = true;                  /* lit again at once, where it was, when it is switched on */
			if (dark || broken) {
				assert_wait(&poke, THREAD_UNINT);
			} else {
				assert_wait_timeout(&poke, THREAD_UNINT, TICK_MS, NSEC_PER_MSEC);
			}
			if (pokes != seen) {
				clear_wait(current_thread(), THREAD_AWAKENED);  /* (as at the loop's end: poked since `power' was read) */
				continue;
			}
			thread_block(THREAD_CONTINUE_NULL);
			continue;
		}
		dark = false;

		if (by_hand) {
			target = want;
		} else if (bl_lux_moved(lux, reference_mlx) || (want > target ? want - target : target - want) > 20) {
			/* a real change of the light (not a flicker), or the user's own move of the curve */
			reference_mlx = lux;
			target = want;
		}
		goal = on == 2 && target > BL_DIMMED_MAX ? BL_DIMMED_MAX : target;
		goal = goal > cap ? cap : goal;
		if (now != goal << 10) {
			/* by hand: there in a fifth of a second; automatic: bl_step()'s pace */
			now = by_hand ? (now < goal << 10 ? now + ((goal << 10) - now + 3) / 4 :
			    now - (now - (goal << 10) + 3) / 4) : bl_step(now, goal << 10);
			behind = true;
		}
		if (behind) {
			behind = !apply((now + 512) >> 10);
		}
		/* asleep until poked only with nothing more to do: a send that failed is tried again at the next tick */
		if (now == goal << 10 && by_hand && (!behind || broken)) {
			assert_wait(&poke, THREAD_UNINT);
		} else {
			assert_wait_timeout(&poke, THREAD_UNINT, TICK_MS, NSEC_PER_MSEC);
		}
		/*
		 * A poke that came after this turn read what it acted on and before the wait above was
		 * declared has woken nobody: without this look the thread would sleep on what it no longer
		 * knows to be true -- for good, where it waits without a time.
		 */
		if (pokes != seen) {
			clear_wait(current_thread(), THREAD_AWAKENED);
			continue;
		}
		thread_block(THREAD_CONTINUE_NULL);
	}
}

/* ---- for other parts of the kernel -------------------------------------------------------------- */

/* the display driver: is the light made in software (then it keeps a copy of the frame to darken) */
bool
hakios_backlight_soft(void)
{
	bl_choose();
	return profile.backend == BL_SOFT;
}

/* ... how much of a pixel to keep (256: all), and whom to tell when that changes */
uint32_t
hakios_backlight_dim(void)
{
	return soft_dim;
}

/* the buttons driver (a press on a dark display that stays dark): the display as iOS last set it, 0 off, 1 on, 2 dimmed */
uint32_t hakios_backlight_power(void);
uint32_t
hakios_backlight_power(void)
{
	return power;
}

void
hakios_backlight_set_redraw(void (*redraw)(void))
{
	soft_redraw = redraw;
}

/* the thermal limiter (bsd/dev/board/thermal.c): the most the panel may show, 0 to 1000 */
void
hakios_backlight_set_cap(uint32_t level)
{
	level = level > BL_LEVEL_MAX ? BL_LEVEL_MAX : level;
	if (level != thermal_cap) {
		thermal_cap = level;
		bl_poke();
	}
}

/* a light sensor's reading */
void
hakios_als_report(uint32_t millilux, const char *source)
{
	ambient_mlx = millilux;
	ambient_source = source;
	if (automatic) {
		bl_poke();
	}
}

/* ---- sysctl hw.backlight ------------------------------------------------------------------------ */

SYSCTL_NODE(_hw, OID_AUTO, backlight, CTLFLAG_RW | CTLFLAG_LOCKED, 0, "the panel's light");

/*
 * (popsicle, 2026-11-23) iOS's own brightness through AppleARMBacklight (drivers/iokit/MiniIOMobileFramebuffer.cpp): 0 to 65536,
 * CoreBrightness's, its automatic curve included -- so the kernel's own automatic brightness is off while iOS gives levels.
 */
void hakios_backlight_from_ios(uint32_t level65536);
void
hakios_backlight_from_ios(uint32_t level65536)
{
	static uint32_t calls;
	uint32_t v = (uint32_t)((uint64_t)(level65536 > 65536 ? 65536 : level65536) * BL_LEVEL_MAX / 65536);

	/* (12-03) just after automatic went off: CoreBrightness's old slider, not taken (see sysctl_level) */
	if (auto_off_at != 0) {
		uint64_t now, ns = 0;

		clock_get_uptime(&now);
		absolutetime_to_nanoseconds(now - auto_off_at, &ns);
		if (ns < 2 * NSEC_PER_SEC) {
			if (++calls <= 30 || calls % 50 == 0) {
				say("backlight: from iOS: %u of 65536 -> level %u NOT taken (automatic just went off; call %u)\n", level65536, v,
				    calls);
			}
			return;
		}
		auto_off_at = 0;
	}
	automatic = 0;
	auto_offset = 0;
	user_level = v;
	if (++calls <= 30 || calls % 50 == 0) {
		say("backlight: from iOS (AppleARMBacklight): %u of 65536 -> level %u (call %u)\n", level65536, v, calls);
	}
	bl_poke();
}

static int
sysctl_level SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg2)
	uint32_t value = *(volatile uint32_t *)arg1;
	int changed = 0;
	int error = sysctl_io_number(req, value, sizeof(value), &value, &changed);

	if (error != 0 || !changed) {
		return error;
	}
	{
		/* (popsicle, 2026-11-23) who sets what, the first 30 writes: whether the slider reaches the kernel */
		static uint32_t writes;
		char who[32] = "";

		if (++writes <= 30) {
			proc_selfname(who, sizeof(who));
			say("backlight: hw.backlight.%s = %u (by %s, write %u)\n", arg1 == &user_level ? "level" : arg1 == &automatic ?
			    "auto" : arg1 == &power ? "power" : "lux", value, who, writes);
		}
	}
	if (arg1 == &user_level) {
		value = value > BL_LEVEL_MAX ? BL_LEVEL_MAX : value;
		user_level = value;
		if (automatic) {
			/* by hand while automatic: the curve moves by the difference */
			auto_offset = (int32_t)value - (int32_t)bl_auto_level(ambient_mlx);
		}
	} else if (arg1 == &automatic) {
		value = value != 0;
		if (value != automatic) {
			auto_offset = 0;
		}
		/*
		 * (12-03, owner: "auto off goes back to what it was before; on real iOS it stays there") Automatic switched off:
		 * the slider takes what is on the panel now, and CoreBrightness's own level (its old slider, which it sends again
		 * as auto goes off) is not taken for 2 s -- a move of the slider by hand after that is.
		 */
		if (automatic && value == 0 && shown_level > 0) {
			user_level = shown_level;
			clock_get_uptime(&auto_off_at);
			say("backlight: automatic off: the level stays at %u (CoreBrightness's own not taken for 2 s)\n", shown_level);
		}
		automatic = value;
	} else if (arg1 == &power) {
		power = value > 2 ? 1 : value;
	} else if (arg1 == &ambient_mlx) {
		ambient_mlx = value;
		ambient_source = "virtual";
	}
	bl_poke();
	return 0;
}

SYSCTL_PROC(_hw_backlight, OID_AUTO, level, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
    __DEVOLATILE(void *, &user_level), 0, sysctl_level, "IU", "the slider, 0 to 1000");
SYSCTL_PROC(_hw_backlight, OID_AUTO, auto, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
    __DEVOLATILE(void *, &automatic), 0, sysctl_level, "IU", "automatic brightness");
SYSCTL_PROC(_hw_backlight, OID_AUTO, power, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
    __DEVOLATILE(void *, &power), 0, sysctl_level, "IU", "the display: 0 off, 1 on, 2 dimmed");
SYSCTL_PROC(_hw_backlight, OID_AUTO, lux, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
    __DEVOLATILE(void *, &ambient_mlx), 0, sysctl_level, "IU", "ambient light, thousandths of a lux");
SYSCTL_UINT(_hw_backlight, OID_AUTO, shown, CTLFLAG_RD | CTLFLAG_LOCKED, __DEVOLATILE(uint32_t *, &shown_level), 0,
    "on the panel now, 0 to 1000");
SYSCTL_UINT(_hw_backlight, OID_AUTO, raw, CTLFLAG_RD | CTLFLAG_LOCKED, __DEVOLATILE(uint32_t *, &shown_raw), 0,
    "the panel's number");
SYSCTL_UINT(_hw_backlight, OID_AUTO, cap, CTLFLAG_RD | CTLFLAG_LOCKED, __DEVOLATILE(uint32_t *, &thermal_cap), 0,
    "the most the panel may show while the phone is hot");
SYSCTL_INT(_hw_backlight, OID_AUTO, offset, CTLFLAG_RD | CTLFLAG_LOCKED, __DEVOLATILE(int32_t *, &auto_offset), 0,
    "the user's move of the automatic curve");

static int
sysctl_names SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	const char *name = arg2 == 0 ? bl_backend_names[profile.backend] : ambient_source;

	return SYSCTL_OUT(req, name, strlen(name) + 1);
}

SYSCTL_PROC(_hw_backlight, OID_AUTO, backend, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, NULL, 0, sysctl_names, "A",
    "dcs, soft or none");
SYSCTL_PROC(_hw_backlight, OID_AUTO, als, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, NULL, 1, sysctl_names, "A",
    "where the light readings come from");

/* ---- start and end ------------------------------------------------------------------------------- */

void
hakios_backlight_init(void)
{
	thread_t thread;
	uint32_t value;

	bl_choose();
	if (PE_parse_boot_argn("bl_level", &value, sizeof(value))) {
		user_level = value > BL_LEVEL_MAX ? BL_LEVEL_MAX : value;
	}
	if (PE_parse_boot_argn("bl_auto", &value, sizeof(value))) {
		automatic = value != 0;
	}
	if (PE_parse_boot_argn("bl_floor", &value, sizeof(value))) {
		soft_floor = value > 256 ? 256 : value;
	}
	say("backlight: board %s, backend %s%s, level %u%s\n", profile.board, bl_backend_names[profile.backend],
	    mode == 1 ? " (backlight=1: looking only)" : "", user_level, automatic ? ", automatic" : "");
	if (profile.backend == BL_DCS) {
		if (!dcs_start() || mode < 2) {
			profile.backend = BL_NONE;
			return;
		}
		say("backlight: dcs: the panel's brightness is ours: %u to %u, %u byte%s%s, %s mode\n", profile.raw_min,
		    profile.raw_max, profile.bytes, profile.bytes == 1 ? "" : "s", profile.bytes == 2 ?
		    (profile.little_endian ? " LSB first" : " MSB first") : "", profile.video_mode ? "video" : "command");
		{
			/*
			 * (popsicle, 2026-11-23) boot-arg backlight_test=1: the panel at its least for 2 s, then its most for 2 s -- whether
			 * the panel itself follows these commands (the screen going dark and bright), whatever user space does
			 */
			uint32_t test = 0;

			if (PE_parse_boot_argn("backlight_test", &test, sizeof(test)) && test) {
				bool a = dcs_send(profile.raw_min);

				say("backlight: test: raw %u (the least) %s: the screen should be dark now\n", profile.raw_min, a ? "sent" : "NOT SENT");
				delay_for_interval(2000, NSEC_PER_MSEC);
				a = dcs_send(profile.raw_max);
				say("backlight: test: raw %u (the most) %s: the screen should be bright now\n", profile.raw_max, a ? "sent" : "NOT SENT");
				delay_for_interval(2000, NSEC_PER_MSEC);
				shown_raw = 0;          /* (the next level is sent whatever it is) */
				say("backlight: test: done\n");
			}
		}
		{
			/* (12-07) the panel at 120 Hz: see panel_hz_120 (the display driver's fb_hz, default 60: nothing sent) */
			uint32_t hz = 120;      /* (default 120 since kernel.dd4-120-1207, as the display driver's fb_hz) */

			(void)PE_parse_boot_argn("fb_hz", &hz, sizeof(hz));
			if (strcmp(profile.board, "popsicle") == 0) {
				dpu_probe();
			}
			if (hz == 120 && strcmp(profile.board, "popsicle") == 0 && !profile.video_mode) {
				/*
				 * (2026-12-14) Both phones' panels already run at 120 Hz as the firmware leaves them: the owner's
				 * (p2 42 02 0a) counts 121 frames a second before the switch, the tester's (p2 42 0d 0b) 120. On the
				 * 0d 0b panel the switch -- this table is the 02 0a's, and its own DT sequence did no better --
				 * stopped the scan-out (0 frames a second, the Apple logo for good, fb_hz=60 the only way round it).
				 * At 100 or more frames a second already, nothing is sent (nor sent back at the run's end).
				 */
				uint32_t before = panel_intf_say("before 120 Hz", 1000);

				if (before >= 100) {
					say("backlight: panel: already at %u Hz as the firmware left it: no switch sent\n", before);
				} else {
					panel_at_120 = panel_switch(panel_hz_120, "to 120 Hz");
					panel_intf_say("after 120 Hz", 1000);
				}
			}
		}
	}
	if (profile.backend == BL_NONE) {
		return;
	}
	if (kernel_thread_start(bl_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_set_thread_name(thread, "backlight");
		thread_deallocate(thread);
	}
}

/*
 * At the run's end (and on a panic's way out): the panel left lit for the loader and whatever comes next (also when it was dark).
 * Tried also when the backend stopped for the run: a dark panel is worse than one more command the controller may not
 * send, and a send has its own limits of time.
 */
void
hakios_backlight_quiesce(void)
{
	if (profile.backend != BL_DCS || profile.raw_restore == 0) {
		return;
	}
	if (panel_at_120) {
		panel_at_120 = !panel_switch(panel_hz_60, "at the run's end, back to 60 Hz");
	}
	if (dcs_send(profile.raw_restore)) {
		say("backlight: at the run's end: the panel back at %u\n", profile.raw_restore);
	}
}
