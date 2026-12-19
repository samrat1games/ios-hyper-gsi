/*
 * /dev/hakios-touch: a queue of touch samples (see sys/board/input.h).
 *
 * The node is open to every user, as the window server reading it (inject26.c, in backboardd) is
 * not root; but what goes through it is every touch on the screen, a passcode's among them, and
 * what is written to it is taken for touches. So:
 *   - only root writes (rwtouch, from the run's jobs or a shell): any other program's samples
 *     would be taps on whatever the screen shows -- an "Allow", a purchase -- refused with EPERM;
 *   - one program reads, the first to open the node for reading (the window server, at its
 *     start): a second gets EBUSY while the first is alive. Two readers would share the queue,
 *     each taking samples from the other -- touches lost to the screen -- and a second could be
 *     any application, watching the passcode typed. Root is let through (a look with rwtouch
 *     read, knowing that it takes them).
 */
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/thread_call.h>
#include <libkern/libkern.h>
#include <miscfs/devfs/devfs.h>
#include <sys/conf.h>
#include <sys/errno.h>
#include <sys/fcntl.h>
#include <sys/kauth.h>
#include <sys/proc.h>
#include <sys/board/input.h>
#include <sys/systm.h>
#include <sys/uio.h>
#include <pexpert/pexpert.h>

#include "kernel.h"

#define TOUCH_QUEUE     512             /* records; a power of two */

/*
 * Boot-arg touch_lat=1: for measuring how long a touch takes to reach the panel, a line for every
 * sample posted ("tl: p TYPE FINGER X Y at US", the time in microseconds of mach_absolute_time),
 * to be matched with the window server's lines about reading it (userland/src/inject.c), drawing
 * (eagl.c) and the display driver's about the frame (MiniIOMobileFramebuffer.cpp): see
 * tools/latency.py.
 */
static uint32_t touch_lat = 2;          /* 2: not yet looked up */

extern void loader_log_line(const char *line);

/*
 * A "tl:" line, for the kernel's drivers: into the loader's log as it is written -- the kernel's own
 * log keeps only the last of a run, and a live look at the loader's (BENCH_FOLLOW) then misses nothing.
 */
void hakios_tl(const char *format, ...) __printflike(1, 2);

void
hakios_tl(const char *format, ...)
{
	char line[192];
	va_list list;

	va_start(list, format);
	vsnprintf(line, sizeof(line), format, list);
	va_end(list);
	loader_log_line(line);
}

static bool
latency_lines(void)
{
	if (touch_lat == 2) {
		uint32_t on = 0;

		touch_lat = PE_parse_boot_argn("touch_lat", &on, sizeof(on)) && on != 0;
	}
	return touch_lat != 0;
}

static LCK_GRP_DECLARE(touch_lck_grp, "hakios-touch");
static LCK_MTX_DECLARE(touch_lock, &touch_lck_grp);

/*
 * the application processor's RPMh command slots (DRV2, TCS0): the touch driver's, the Wi-Fi's, the memory vote's -- and the
 * modem's rails (mpss.c), which take the SoC's lock for the same slots: one lock for all of them, soc.c's (two locks let
 * the modem and the others write one slot at once)
 */
extern lck_mtx_t hakios_rsc_lock;
void hakios_rpmh_lock(void) { lck_mtx_lock(&hakios_rsc_lock); }
void hakios_rpmh_unlock(void) { lck_mtx_unlock(&hakios_rsc_lock); }
static struct hakios_touch touch_queue[TOUCH_QUEUE];
static uint32_t touch_head, touch_tail;        /* read from head, add at tail */

/*
 * The way out when nothing else is at hand: five fingers held on the screen for a second and a
 * half end the run -- control goes back to the loader, as when loader_return_after expires.
 * Only a driver's fingers count, not samples a program writes to the device.
 */
#define EXIT_FINGERS    5
#define EXIT_HOLD_MS    1500

static thread_call_t exit_call;
static uint32_t fingers_down;           /* one bit for each finger a driver says is down */

static void
exit_hold_elapsed(__unused thread_call_param_t p0, __unused thread_call_param_t p1)
{
	printf("\n--- %d fingers held on the screen for %d ms: back to the loader ---\n", EXIT_FINGERS, EXIT_HOLD_MS);
	hakios_adreno_stop();
	loader_return();
}

/* With touch_lock held. */
static void
count_fingers(uint32_t type, uint32_t finger)
{
	int before = __builtin_popcount(fingers_down), now;
	uint64_t deadline;

	if (finger >= 32 || exit_call == NULL || (type != HAKIOS_TOUCH_DOWN && type != HAKIOS_TOUCH_UP)) {
		return;
	}
	if (type == HAKIOS_TOUCH_DOWN) {
		fingers_down |= 1u << finger;
	} else {
		fingers_down &= ~(1u << finger);
	}
	now = __builtin_popcount(fingers_down);
	if (now >= EXIT_FINGERS && before < EXIT_FINGERS) {
		clock_interval_to_deadline(EXIT_HOLD_MS, NSEC_PER_MSEC, &deadline);
		thread_call_enter_delayed(exit_call, deadline);
	} else if (now < EXIT_FINGERS && before >= EXIT_FINGERS) {
		thread_call_cancel(exit_call);
	}
}

static void
touch_post(uint32_t type, uint32_t finger, uint32_t x, uint32_t y, bool from_driver)
{
	struct hakios_touch *t;

	lck_mtx_lock(&touch_lock);
	if (touch_tail - touch_head == TOUCH_QUEUE) {
		touch_head++;                   /* nobody reads: drop the oldest */
	}
	t = &touch_queue[touch_tail++ % TOUCH_QUEUE];
	t->time = mach_absolute_time();
	if (latency_lines()) {
		uint64_t ns;

		absolutetime_to_nanoseconds(t->time, &ns);
		hakios_tl("tl: p %u %u %u %u at %llu\n", type, finger, x, y, ns / 1000);
	}
	t->type = type;
	t->finger = finger;
	t->x = x > 65535 ? 65535 : x;
	t->y = y > 65535 ? 65535 : y;
	if (from_driver) {
		count_fingers(type, finger);
	}
	lck_mtx_unlock(&touch_lock);
	wakeup(&touch_queue);
}

/* when a finger last touched the screen, in absolute time */
uint64_t hakios_touch_last;

void
hakios_touch_post(uint32_t type, uint32_t finger, uint32_t x, uint32_t y)
{
	hakios_touch_last = mach_absolute_time();
	touch_post(type, finger, x, y, true);
}

/* the program reading the queue (its process ID), 0: none yet; with touch_lock held */
static int touch_reader;

static bool
touch_root(void)
{
	return suser(kauth_cred_get(), NULL) == 0;
}

static int
touch_open(__unused dev_t dev, int flags, __unused int devtype, __unused struct proc *p)
{
	int me = proc_selfpid(), held = 0, error = 0;

	if ((flags & FWRITE) != 0 && !touch_root()) {
		return EPERM;
	}
	if ((flags & FREAD) == 0 || touch_root()) {
		return 0;
	}
	lck_mtx_lock(&touch_lock);
	if (touch_reader != 0 && touch_reader != me) {
		proc_t reader = proc_find(touch_reader);

		if (reader != NULL) {
			proc_rele(reader);
			held = touch_reader;
			error = EBUSY;
		}
	}
	if (error == 0) {
		touch_reader = me;      /* (the one before gone: its process ended without the node's last close) */
	}
	lck_mtx_unlock(&touch_lock);
	if (error != 0) {
		printf("hakios-touch: pid %d may not read the touches: pid %d does\n", me, held);
	}
	return error;
}

/* (the node's last close: nobody has it open any more) */
static int
touch_close(__unused dev_t dev, __unused int flags, __unused int devtype, __unused struct proc *p)
{
	lck_mtx_lock(&touch_lock);
	touch_reader = 0;
	lck_mtx_unlock(&touch_lock);
	return 0;
}

static int
touch_read(__unused dev_t dev, struct uio *uio, __unused int ioflag)
{
	struct hakios_touch t;
	int error = 0, moved = 0;

	if (uio_resid(uio) < (user_ssize_t)sizeof(t)) {
		/* (room for no record: refused at once, not slept on until a touch and then answered as the end of the file) */
		return EINVAL;
	}
	lck_mtx_lock(&touch_lock);
	while (touch_head == touch_tail) {
		error = msleep(&touch_queue, &touch_lock, PZERO | PCATCH, "hakios-touch", NULL);
		if (error) {
			lck_mtx_unlock(&touch_lock);
			return error;
		}
	}
	while (touch_head != touch_tail && uio_resid(uio) >= (user_ssize_t)sizeof(t)) {
		t = touch_queue[touch_head++ % TOUCH_QUEUE];
		lck_mtx_unlock(&touch_lock);
		error = uiomove((caddr_t)&t, sizeof(t), uio);
		lck_mtx_lock(&touch_lock);
		if (error) {
			break;
		}
		moved++;
	}
	lck_mtx_unlock(&touch_lock);
	return moved ? 0 : error;
}

static int
touch_write(__unused dev_t dev, struct uio *uio, __unused int ioflag)
{
	struct hakios_touch t;
	int error = 0;

	if (!touch_root()) {
		return EPERM;           /* (also for a descriptor root opened and handed on) */
	}
	while (uio_resid(uio) >= (user_ssize_t)sizeof(t)) {
		error = uiomove((caddr_t)&t, sizeof(t), uio);
		if (error) {
			break;
		}
		if (t.type < HAKIOS_TOUCH_DOWN || t.type > HAKIOS_BUTTON_UP) {
			return EINVAL;
		}
		touch_post(t.type, t.finger, t.x, t.y, false);
	}
	return error;
}

static const struct cdevsw touch_cdevsw = {
	.d_open = touch_open, .d_close = touch_close, .d_read = touch_read, .d_write = touch_write,
	.d_ioctl = eno_ioctl, .d_stop = eno_stop, .d_reset = eno_reset, .d_select = eno_select,
	.d_mmap = eno_mmap, .d_strategy = eno_strat, .d_type = 0
};

/*
 * (2026-12-06) /dev/hakios-rear-touch: the rear screen's fingers (board/goodix.c in rear mode), the same records as
 * /dev/hakios-touch, for reard (components/rear/reard.m), which draws that screen and turns taps and swipes on it into
 * play/pause, next/previous and the like. A queue of its own: none of these are touches on the main screen. Only root reads
 * it (reard runs as root); it cannot be written. With nobody reading, the oldest are dropped.
 */
#define REAR_QUEUE      128             /* records; a power of two */

static struct hakios_touch rear_queue[REAR_QUEUE];
static uint32_t rear_head, rear_tail;   /* with touch_lock held */

void
hakios_rear_touch_post(uint32_t type, uint32_t finger, uint32_t x, uint32_t y)
{
	struct hakios_touch *t;

	lck_mtx_lock(&touch_lock);
	if (rear_tail - rear_head == REAR_QUEUE) {
		rear_head++;
	}
	t = &rear_queue[rear_tail++ % REAR_QUEUE];
	t->time = mach_absolute_time();
	t->type = type;
	t->finger = finger;
	t->x = x > 65535 ? 65535 : x;
	t->y = y > 65535 ? 65535 : y;
	lck_mtx_unlock(&touch_lock);
	wakeup(&rear_queue);
}

static int
rear_open(__unused dev_t dev, int flags, __unused int devtype, __unused struct proc *p)
{
	return (flags & FWRITE) != 0 ? EPERM : touch_root() ? 0 : EPERM;
}

static int
rear_close(__unused dev_t dev, __unused int flags, __unused int devtype, __unused struct proc *p)
{
	return 0;
}

static int
rear_read(__unused dev_t dev, struct uio *uio, __unused int ioflag)
{
	struct hakios_touch t;
	int error = 0, moved = 0;

	if (uio_resid(uio) < (user_ssize_t)sizeof(t)) {
		return EINVAL;
	}
	lck_mtx_lock(&touch_lock);
	while (rear_head == rear_tail) {
		error = msleep(&rear_queue, &touch_lock, PZERO | PCATCH, "hakios-rear-touch", NULL);
		if (error) {
			lck_mtx_unlock(&touch_lock);
			return error;
		}
	}
	while (rear_head != rear_tail && uio_resid(uio) >= (user_ssize_t)sizeof(t)) {
		t = rear_queue[rear_head++ % REAR_QUEUE];
		lck_mtx_unlock(&touch_lock);
		error = uiomove((caddr_t)&t, sizeof(t), uio);
		lck_mtx_lock(&touch_lock);
		if (error) {
			break;
		}
		moved++;
	}
	lck_mtx_unlock(&touch_lock);
	return moved ? 0 : error;
}

static const struct cdevsw rear_cdevsw = {
	.d_open = rear_open, .d_close = rear_close, .d_read = rear_read, .d_write = eno_rdwrt,
	.d_ioctl = eno_ioctl, .d_stop = eno_stop, .d_reset = eno_reset, .d_select = eno_select,
	.d_mmap = eno_mmap, .d_strategy = eno_strat, .d_type = 0
};

/* made by the rear touch driver once it is started (board/goodix.c hakios_goodix_rear_init) */
void
hakios_rear_touch_device(void)
{
	static bool made;
	int major;

	if (made) {
		return;
	}
	made = true;
	major = cdevsw_add(-1, &rear_cdevsw);
	if (major < 0 || devfs_make_node(makedev(major, 0), DEVFS_CHAR, UID_ROOT, GID_WHEEL, 0600, "hakios-rear-touch") == NULL) {
		printf("hakios-rear-touch: cannot create the device\n");
	}
}

void
hakios_input_init(void)
{
	int major = cdevsw_add(-1, &touch_cdevsw);

	if (major < 0 || devfs_make_node(makedev(major, 0), DEVFS_CHAR, UID_ROOT, GID_WHEEL, 0666, "hakios-touch") == NULL) {
		printf("hakios-touch: cannot create the device\n");
	}
	exit_call = thread_call_allocate(exit_hold_elapsed, NULL);
}

/*
 * (popsicle 12-10 bench1) A robot finger for benchmarks without anybody at the phone: boot-arg autotouch=N runs N cycles of
 * gestures on the LOCK SCREEN, autotouch_at=S seconds after this kernel's cputop started (default 150), autotouch_scene=M
 * (bit 0 Control Center open/close twice, bit 1 the widgets page + scrolling it; default 3). The screen is woken with a press
 * of the side button if it is dark. Each gesture is a finger (AT_FINGER) moved in steps of AT_STEP_MS, through
 * hakios_touch_post as a touch screen's would be (0..65535 across the width and down the height). Nothing that unlocks: no
 * passcode, no swipe up from the bottom edge except while Control Center is open (that closes it). A real finger on the
 * screen (hakios_touch_last newer than the robot's own last) stops the robot at once. "autotouch:" lines.
 */
#define AT_FINGER       5
#define AT_STEP_MS      8
#define AT_UNIT         65535u

static uint32_t at_cycles, at_after = 150, at_scene = 3;
static uint64_t at_mine;                 /* the robot's last post, absolute time */
static bool at_stopped;

static bool
at_real_finger(void)
{
	/* (any post that is not the robot's own -- a finger, a button -- moved hakios_touch_last past it) */
	if (!at_stopped && at_mine != 0 && hakios_touch_last != at_mine) {
		at_stopped = true;
		hakios_tl("autotouch: a real finger or button: the robot stops\n");
	}
	return at_stopped;
}

static void
at_post(uint32_t type, uint32_t finger, uint32_t x, uint32_t y)
{
	hakios_touch_post(type, finger, x, y);
	at_mine = hakios_touch_last;
}

static void
at_wait(uint32_t ms)
{
	delay_for_interval(ms, NSEC_PER_MSEC);
}

/* from (x0, y0) to (x1, y1), thousandths of the width and height, in `ms` */
static void
at_swipe(uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1, uint32_t ms)
{
	uint32_t steps = ms / AT_STEP_MS;

	if (at_real_finger()) {
		return;
	}
	steps = steps < 2 ? 2 : steps;
	at_post(HAKIOS_TOUCH_DOWN, AT_FINGER, x0 * AT_UNIT / 1000, y0 * AT_UNIT / 1000);
	for (uint32_t i = 1; i <= steps; i++) {
		int64_t x = (int64_t)x0 + ((int64_t)x1 - (int64_t)x0) * (int64_t)i / (int64_t)steps;
		int64_t y = (int64_t)y0 + ((int64_t)y1 - (int64_t)y0) * (int64_t)i / (int64_t)steps;

		at_wait(AT_STEP_MS);
		at_post(HAKIOS_TOUCH_MOVE, AT_FINGER, (uint32_t)x * AT_UNIT / 1000, (uint32_t)y * AT_UNIT / 1000);
	}
	at_wait(AT_STEP_MS);
	at_post(HAKIOS_TOUCH_UP, AT_FINGER, x1 * AT_UNIT / 1000, y1 * AT_UNIT / 1000);
}

extern uint32_t hakios_backlight_power(void);

static void
at_wake(void)
{
	if (hakios_backlight_power() == 1 || at_real_finger()) {
		return;
	}
	hakios_tl("autotouch: the screen is %s: the side button\n", hakios_backlight_power() == 0 ? "off" : "dimmed");
	at_post(HAKIOS_BUTTON_DOWN, HAKIOS_BUTTON_LOCK, 0, 0);
	at_wait(90);
	at_post(HAKIOS_BUTTON_UP, HAKIOS_BUTTON_LOCK, 0, 0);
	at_wait(2500);
}

static void
autotouch_thread(void *arg __unused, wait_result_t w __unused)
{
	at_wait(at_after * 1000);
	hakios_tl("autotouch: %u cycles, scenes %#x\n", at_cycles, at_scene);
	for (uint32_t c = 0; c < at_cycles && !at_real_finger(); c++) {
		uint64_t t0 = mach_absolute_time(), ns;

		at_wake();
		if (at_scene & 1) {
			for (int k = 0; k < 2; k++) {
				at_swipe(900, 4, 900, 550, 280);        /* Control Center down from the top right corner */
				at_wait(1500);
				at_swipe(500, 990, 500, 450, 280);      /* ... and closed by the bottom edge */
				at_wait(1500);
			}
		}
		if (at_scene & 2) {
			at_swipe(120, 550, 880, 550, 300);              /* the widgets page, from the lock screen */
			at_wait(1500);
			for (int k = 0; k < 4; k++) {
				at_swipe(500, 750, 500, 300, 220);      /* scroll its widgets up ... */
				at_wait(600);
				at_swipe(500, 300, 500, 750, 220);      /* ... and down */
				at_wait(600);
			}
			at_swipe(880, 550, 120, 550, 300);              /* back to the lock screen */
			at_wait(1500);
		}
		absolutetime_to_nanoseconds(mach_absolute_time() - t0, &ns);
		hakios_tl("autotouch: cycle %u done in %llu ms (screen %u)\n", c + 1, ns / NSEC_PER_MSEC, hakios_backlight_power());
	}
	hakios_tl("autotouch: finished\n");
}

void hakios_autotouch_start(void);
void
hakios_autotouch_start(void)
{
	thread_t th;

	if (!PE_parse_boot_argn("autotouch", &at_cycles, sizeof(at_cycles)) || at_cycles == 0) {
		return;
	}
	(void)PE_parse_boot_argn("autotouch_at", &at_after, sizeof(at_after));
	(void)PE_parse_boot_argn("autotouch_scene", &at_scene, sizeof(at_scene));
	if (kernel_thread_start(autotouch_thread, NULL, &th) == KERN_SUCCESS) {
		thread_deallocate(th);
	}
}
