/*
 * libhakios-hangwatch.dylib (2026-12-08, DIAGNOSTIC images; etc/inject.conf names the processes): where a process's MAIN
 * THREAD is when it stops answering. Copied to hakios27/components/debug/hangwatch.c by build-all242.sh.
 *
 * Why: (A) the first letter typed into Settings' / the App Store's search field shows late (Safari's does not); GPU spares
 * made no difference, so something on a main thread waits. (B) ~2 boots in 20 stall at the Apple logo (window server
 * stops after 3 frames; locationd spins / crashes at boot = symptom).
 *
 * How: a watcher thread sends an empty block to the main queue every 50 ms. Armed only once the main queue has answered
 * one (a daemon whose main thread never runs the main queue is never watched). When a block waits 150 ms or more, the
 * main thread is sampled every 25 ms (suspended for the read, frame chain walked) until the block runs; then ONE report:
 *   "hangwatch: NAME[PID] hang N ms (since boot S s), K samples, G different stacks"
 *   "hangwatch:   stack 1 (x of K): IMAGE 0xUNSLID SYMBOL+OFF | ..."   (UNSLID = address - image slide: syms27.txt order)
 * A hang of 2 s or more gets one look at EVERY thread (name, CPU, stack) while it lasts (first 3 such hangs only).
 * Limits: 30 reports per process; nothing changed in the process.
 */
#include <dispatch/dispatch.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <mach-o/dyld.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/sysctl.h>
#include <time.h>
#include <unistd.h>

extern int proc_name(int pid, void *buf, uint32_t size);

#define STRIP(a)        ((a) & 0x0000007fffffffffULL)
#define PING_US         50000
#define HANG_MS         150
#define SAMPLE_US       25000
#define ALL_THREADS_MS  2000
#define MAX_SAMPLES     160
#define DEPTH           16
#define MAX_REPORTS     30

static int console = -1;
static char me[64];
static thread_t main_thread = MACH_PORT_NULL;
static atomic_ulong answered;           /* pings the main queue has run */
static double armed_ms;                 /* (v2) when the main queue first answered: images loaded after it are named */

static void say(const char *fmt, ...)
{
	char line[700];
	va_list ap;
	va_start(ap, fmt);
	int n = vsnprintf(line, sizeof(line) - 1, fmt, ap);
	va_end(ap);
	if (n < 0) return;
	if (n > (int)sizeof(line) - 2) n = (int)sizeof(line) - 2;
	line[n++] = '\n';
	if (console < 0) console = open("/dev/console", O_WRONLY | O_NOCTTY | O_NONBLOCK | O_CLOEXEC);
	if (console >= 0) (void)write(console, line, (size_t)n);
}

static double now_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1000.0 + ts.tv_nsec / 1e6;
}

static long boot_s(void)
{
	struct timeval bt;
	size_t len = sizeof(bt);
	if (sysctlbyname("kern.boottime", &bt, &len, NULL, 0) != 0) return -1;
	return (long)(time(NULL) - bt.tv_sec);
}

/* "IMAGE 0xUNSLID SYMBOL+OFF" */
static void where(uint64_t pc, char *out, size_t size)
{
	Dl_info info;
	if (pc == 0 || !dladdr((void *)pc, &info) || info.dli_fname == NULL) {
		snprintf(out, size, "0x%llx", (unsigned long long)pc);
		return;
	}
	const char *img = strrchr(info.dli_fname, '/');
	img = img ? img + 1 : info.dli_fname;
	intptr_t slide = 0;
	for (uint32_t i = 0; i < _dyld_image_count(); i++) {
		if ((const void *)_dyld_get_image_header(i) == info.dli_fbase) {
			slide = _dyld_get_image_vmaddr_slide(i);
			break;
		}
	}
	if (info.dli_sname != NULL && strcmp(info.dli_sname, "<redacted>") != 0)
		snprintf(out, size, "%.24s 0x%llx %.40s+%llu", img, (unsigned long long)(pc - (uint64_t)slide), info.dli_sname,
		    (unsigned long long)(pc - (uint64_t)info.dli_saddr));
	else
		snprintf(out, size, "%.24s 0x%llx", img, (unsigned long long)(pc - (uint64_t)slide));
}

/* one thread's frames (suspended for the read) */
static int walk(thread_t th, uint64_t *pcs, int max)
{
	pthread_t pt = pthread_from_mach_thread_np(th);
	uint64_t lo = 0, hi = 0;
	int n = 0;
	if (pt) {
		hi = (uint64_t)pthread_get_stackaddr_np(pt);
		lo = hi - pthread_get_stacksize_np(pt);
	}
	if (thread_suspend(th) != KERN_SUCCESS) return 0;
	arm_thread_state64_t ts;
	mach_msg_type_number_t sc = ARM_THREAD_STATE64_COUNT;
	if (thread_get_state(th, ARM_THREAD_STATE64, (thread_state_t)&ts, &sc) == KERN_SUCCESS) {
		pcs[n++] = STRIP(arm_thread_state64_get_pc(ts));
		if (n < max) pcs[n++] = STRIP(arm_thread_state64_get_lr(ts));
		uint64_t fp = STRIP(arm_thread_state64_get_fp(ts));
		while (n < max && fp && (fp & 7) == 0 && (hi == 0 || (fp >= lo && fp + 16 <= hi))) {
			uint64_t next = ((uint64_t *)fp)[0], ret = ((uint64_t *)fp)[1];
			if (ret == 0) break;
			pcs[n++] = STRIP(ret);
			if (STRIP(next) <= fp) break;
			fp = STRIP(next);
		}
	}
	thread_resume(th);
	return n;
}

static void tell_frames(const char *head, const uint64_t *pcs, int n)
{
	char line[680], one[96];
	size_t used = (size_t)snprintf(line, sizeof(line), "hangwatch:   %s", head);
	for (int i = 0; i < n; i++) {
		where(pcs[i], one, sizeof(one));
		size_t len = strlen(one);
		if (used + len + 4 >= sizeof(line)) {
			say("%s", line);
			used = (size_t)snprintf(line, sizeof(line), "hangwatch:     ...");
		}
		used += (size_t)snprintf(line + used, sizeof(line) - used, "%s%s", i ? " | " : " ", one);
	}
	say("%s", line);
}

static void look_all(void)
{
	thread_act_array_t threads;
	mach_msg_type_number_t count;
	thread_t self = mach_thread_self();
	if (task_threads(mach_task_self(), &threads, &count) != KERN_SUCCESS) return;
	say("hangwatch: %s[%d] every thread (%u):", me, getpid(), count);
	for (mach_msg_type_number_t t = 0; t < count; t++) {
		if (threads[t] == self) continue;
		char name[64] = "", head[160];
		pthread_t pt = pthread_from_mach_thread_np(threads[t]);
		if (pt) pthread_getname_np(pt, name, sizeof(name));
		struct thread_basic_info bi;
		mach_msg_type_number_t bc = THREAD_BASIC_INFO_COUNT;
		unsigned long long cpu = 0;
		int state = -1;
		if (thread_info(threads[t], THREAD_BASIC_INFO, (thread_info_t)&bi, &bc) == KERN_SUCCESS) {
			state = bi.run_state;
			cpu = (unsigned long long)bi.user_time.seconds * 1000 + bi.user_time.microseconds / 1000 +
			    (unsigned long long)bi.system_time.seconds * 1000 + bi.system_time.microseconds / 1000;
		}
		uint64_t pcs[DEPTH];
		int n = walk(threads[t], pcs, DEPTH);
		snprintf(head, sizeof(head), "thread %u '%s' state %d cpu %llu ms:", t, name, state, cpu);
		tell_frames(head, pcs, n);
	}
	for (mach_msg_type_number_t t = 0; t < count; t++) mach_port_deallocate(mach_task_self(), threads[t]);
	vm_deallocate(mach_task_self(), (vm_address_t)threads, count * sizeof(thread_t));
	mach_port_deallocate(mach_task_self(), self);
}

static void ping(void *ctx)
{
	(void)ctx;
	atomic_fetch_add(&answered, 1);
}

static uint64_t samples[MAX_SAMPLES][DEPTH];
static int depths[MAX_SAMPLES];

static void report(double ms, int k, bool all_looked)
{
	int group[MAX_SAMPLES], groups = 0, members[MAX_SAMPLES];
	for (int i = 0; i < k; i++) {
		int g;
		for (g = 0; g < groups; g++) {
			int r = group[g];
			if (depths[r] == depths[i] && memcmp(samples[r], samples[i], sizeof(uint64_t) * (size_t)depths[i]) == 0) break;
		}
		if (g == groups) {
			group[groups] = i;
			members[groups] = 0;
			groups++;
		}
		members[g]++;
	}
	say("hangwatch: %s[%d] hang %.0f ms (since boot %ld s), %d samples, %d different stacks%s", me, getpid(), ms, boot_s(), k,
	    groups, all_looked ? ", every thread looked at" : "");
	/* the most common first, at most 4 */
	for (int shown = 0; shown < 4 && shown < groups; shown++) {
		int best = -1;
		for (int g = 0; g < groups; g++)
			if (members[g] > 0 && (best < 0 || members[g] > members[best])) best = g;
		if (best < 0) break;
		char head[64];
		snprintf(head, sizeof(head), "stack %d (%d of %d):", shown + 1, members[best], k);
		tell_frames(head, samples[group[best]], depths[group[best]]);
		members[best] = 0;
	}
}

static void *watcher(void *arg)
{
	(void)arg;
	pthread_setname_np("hakios-hangwatch");
	dispatch_queue_t mq = dispatch_get_main_queue();
	int reports = 0, all_looks = 0;
	/* armed once the main queue has run a block */
	dispatch_async_f(mq, NULL, ping);
	while (atomic_load(&answered) == 0) usleep(200000);
	say("hangwatch: %s[%d] armed (main queue answers; hang = %d ms; images loaded from now on are named)", me, getpid(), HANG_MS);
	armed_ms = now_ms();
	while (reports < MAX_REPORTS) {
		unsigned long before = atomic_load(&answered);
		double t0 = now_ms();
		dispatch_async_f(mq, NULL, ping);
		int k = 0;
		bool looked = false;
		while (atomic_load(&answered) == before) {
			usleep(k == 0 ? 5000 : SAMPLE_US);
			double waited = now_ms() - t0;
			if (waited < HANG_MS) continue;
			if (k < MAX_SAMPLES) {
				depths[k] = walk(main_thread, samples[k], DEPTH);
				k++;
			}
			if (!looked && waited >= ALL_THREADS_MS && all_looks < 3) {
				look_all();
				looked = true;
				all_looks++;
			}
		}
		double ms = now_ms() - t0;
		if (k > 0) {
			report(ms, k, looked);
			reports++;
		}
		usleep(PING_US);
	}
	say("hangwatch: %s[%d] %d reports: stops here", me, getpid(), MAX_REPORTS);
	return NULL;
}

/*
 * (12-08 ~22:00, v2) the first-letter freezes (Settings 3.7 s, App Store 2.6 s) were INSIDE dyld: something big loads on
 * the first key press. Every image added once the main queue has answered (= after launch) is named, with its time:
 *   "hangwatch: NAME[PID] loads PATH (+T ms since armed, N so far)"   (first 300)
 */
static atomic_int loads;

static void image_added(const struct mach_header *mh, intptr_t slide)
{
	(void)slide;
	if (armed_ms == 0) return;
	int n = atomic_fetch_add(&loads, 1) + 1;
	if (n > 300) return;
	Dl_info info;
	const char *path = dladdr(mh, &info) && info.dli_fname ? info.dli_fname : "?";
	say("hangwatch: %s[%d] loads %s (+%.0f ms since armed, %d so far)", me, getpid(), path, now_ms() - armed_ms, n);
}

__attribute__((constructor)) static void hangwatch_start(void)
{
	_dyld_register_func_for_add_image(image_added);   /* (called for the images already there too: armed_ms 0 -> silent) */
	if (proc_name(getpid(), me, sizeof(me)) <= 0) strcpy(me, "?");
	main_thread = mach_thread_self();       /* constructors run on the main thread */
	pthread_t t;
	pthread_attr_t a;
	pthread_attr_init(&a);
	pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
	pthread_create(&t, &a, watcher, NULL);
	pthread_attr_destroy(&a);
}
