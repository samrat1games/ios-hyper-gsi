/*
 * locationd's Mescal signer given up before it asks fairplayd anything (iOS 26/27; etc/inject.conf names locationd).
 *
 * locationd signs some of the data it sends to Apple with a CLMescalSigner, made on one of its silos (the serial
 * queues its work is divided among). -[CLMescalSigner initInSilo:] first sets up a FairPlay SAP session, a call
 * into fairplayd that waits for the answer. fairplayd here leaves the moment it starts (it wants an IOKit user
 * client this kernel has not got: userland/userland/mkjobs.py) and launchd starts it again only when asked, at most every ten minutes, so
 * the answer never comes. The silo is held for good, and whatever needs it waits behind it: the clients' XPC
 * requests, locationd's main thread, the synchronous CoreLocation calls locationd makes to itself. Settings >
 * Privacy & Security never opens, and an application that asks for its location authorization before its first
 * frame stays black.
 *
 * locationd has its own way out. When the SAP setup fails, initInSilo: releases the half-made signer and returns
 * nil ("MESCAL: Could not derive hardware info for SAPInit"), and locationd carries on without that signature; its
 * -dealloc then finds nothing to tear down (27.2's code, 24B119, read for this). The method is replaced by exactly
 * that ending, reached without the call that never returns. Nothing is lost that a phone without FairPlay could
 * have had.
 *
 * After the OnePlus Nord 2 port of iOS (frxncyyy/ios-denniz, its locfix2; MIT), which found locationd's silo
 * held so on its phone and made the SAP setup fail in locationd's own code. Its other change, locationd's
 * questions to itself about authorization answered "always" in place, is not done here: those calls waited
 * only behind the held silo, as they never do on an iPhone, and with the signer gone they are answered by
 * Apple's code as there.
 *
 * (2026-11-25) And a bundle path that is no bundle is not taken for one. A daemon may register with locationd under
 * a bundle path of its own (entitlement com.apple.locationd.effective_bundle; most name one in
 * /System/Library/LocationBundles). locationd (24A437, the client registration at 0x100038cf0 of its binary) resolves
 * the links in it, makes a directory URL of it, asks -[NSURL checkResourceIsReachableAndReturnError:] and, when that
 * says yes, takes [[NSBundle bundleWithURL:] bundlePath] as a string without looking at it: strlen(NULL), signal 11
 * (pc __platform_strlen+4, called from 0x100057260). The two answer differently for a link that leads nowhere: the
 * URL check is faccessat(AT_SYMLINK_NOFOLLOW) (the link is there), NSBundle stats what the link leads to (nothing:
 * nil), and -stringByResolvingSymlinksInPath gives such a path back as it was. The system image had eleven such links
 * in LocationBundles (darwin/tools/mkimage26.py: they led into the PC's unpacked tree); a client that names one
 * crashed locationd every time it registered. Here a directory URL is reachable only when what it names, links
 * followed, is a directory -- what NSBundle will want of it -- and locationd then refuses the client in its own
 * words ("Failed bundle-path masquerading attempt"), as for a path that is not there.
 *
 * (2026-11-25, round 5) And locationd is kept from spinning for minutes. In the round-4 boot (boot-r4-freeze.log) the
 * first locationd used a whole core from ~30 s after its start until it ended ~5 minutes later (cputop: 27-29.8 s of
 * CPU in every 30 s; the window server drew 2 frames in 35 s meanwhile); the next one, started at once, was idle
 * (638 ms in its first 30 s). Not seen in any earlier boot (b8, b10: up to 13 minutes, locationd never among the top).
 * What spins is not known: no stacks. Not the bundle-path guard above (it never refused a path: its line would be in
 * the log, and locationd's console lines do reach it at run time), not the Mescal signer (initInSilo: never called in
 * that boot), not locsim (same as before, idle). What changed for locationd is that the eleven links in
 * /System/Library/LocationBundles now lead to their bundles (darwin/tools/mkimage26.py): locationd's own clients with
 * the FindMyDevice bundle (CLSeparationAlertsService, CLDurianCommuteMetricManager: startUpdatingLocation) and the
 * system services' CLRequiredCapabilities (CLCapabilityMonitor) are now reached -- UNCONFIRMED which, if any.
 * So a thread watches locationd's own CPU, every 30 s (task_threads + thread_info, a few microseconds): a window
 * with 20 s or more of CPU is a spin; the busiest thread is named (its name, its dispatch queue) and its stack is
 * read three times (registers and frame chain, the thread held only while they are read) for the next look at the
 * disassembly; a second such window in a row ends locationd (_exit(0): launchd starts it again on the next client's
 * message, as after the ~5-minute ends it has here anyway), the way the round-4 boot got its core back. And it says
 * whether locationd's main queue still runs a block (a client waiting on a held locationd is SpringBoard's
 * suspected stall at the lock, 2026-11-25).
 */
#include <dispatch/dispatch.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <mach-o/dyld.h>
#include <mach/mach.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <unistd.h>

/* -(id)initInSilo:(CLSilo *)silo, as the runtime spells it: the one shape this replacement is written for */
#define INIT_IN_SILO_TYPES      "@24@0:8@16"
/* -(BOOL)checkResourceIsReachableAndReturnError:(NSError **)error */
#define REACHABLE_TYPES         "B24@0:8^@16"
/* NSFileReadNoSuchFileError, in NSCocoaErrorDomain */
#define NO_SUCH_FILE            260

/* the console, opened once at the start (before anything can take it away); -1: opened for each line */
static int console = -1;

static void
say(const char *format, ...)
{
	char line[300];
	va_list ap;
	int fd;

	va_start(ap, format);
	vsnprintf(line, sizeof(line), format, ap);
	va_end(ap);
	if (console >= 0) {
		write(console, line, strlen(line));
		return;
	}
	fd = open("/dev/console", O_WRONLY | O_NOCTTY);
	if (fd >= 0) {
		write(fd, line, strlen(line));
		close(fd);
	}
}

/* Apple's method, kept: never called (it is the call that does not return), named in the first refusal */
static IMP original_init_in_silo;

static id
init_in_silo(id self, SEL sel, id silo)
{
	static int told;

	(void)sel;
	(void)silo;
	if (!told) {
		told = 1;
		say("locationd: a Mescal signer refused before its FairPlay setup (Apple's initInSilo: at %p not called): "
		    "location data goes unsigned\n", (void *)original_init_in_silo);
	}
	((void (*)(id, SEL))objc_msgSend)(self, sel_registerName("release"));
	return nil;
}

/* Apple's -[NSURL checkResourceIsReachableAndReturnError:], called first every time */
static IMP original_reachable;

static bool
url_says(id url, const char *selector)
{
	return ((bool (*)(id, SEL))objc_msgSend)(url, sel_registerName(selector));
}

static bool
reachable(id self, SEL sel, id *error)
{
	static int told;
	bool yes = ((bool (*)(id, SEL, id *))original_reachable)(self, sel, error);
	const char *path;
	struct stat st;
	int why;

	if (!yes || !url_says(self, "isFileURL") || !url_says(self, "hasDirectoryPath")) {
		return yes;
	}
	path = ((const char *(*)(id, SEL))objc_msgSend)(self, sel_registerName("fileSystemRepresentation"));
	if (path == NULL) {
		return yes;
	}
	if (stat(path, &st) == 0) {
		if (S_ISDIR(st.st_mode)) {
			return yes;             /* (all of locationd's own directories, and every bundle that is one) */
		}
		why = ENOTDIR;
	} else {
		why = errno;
	}
	if (__atomic_fetch_add(&told, 1, __ATOMIC_RELAXED) < 8) {
		say("locationd: %.160s: no directory behind it (%s): not reachable, no bundle is made of it\n", path, strerror(why));
	}
	if (error != NULL) {
		Class errors = objc_getClass("NSError"), strings = objc_getClass("NSString");
		id domain = strings == Nil ? nil :
		    ((id (*)(Class, SEL, const char *))objc_msgSend)(strings, sel_registerName("stringWithUTF8String:"), "NSCocoaErrorDomain");

		*error = errors == Nil || domain == nil ? nil :
		    ((id (*)(Class, SEL, id, long, id))objc_msgSend)(errors, sel_registerName("errorWithDomain:code:userInfo:"), domain,
		    (long)NO_SUCH_FILE, nil);
	}
	return false;
}

static void
guard_bundle_paths(void)
{
	Class url = objc_getClass("NSURL");
	Method method = url != Nil ? class_getInstanceMethod(url, sel_registerName("checkResourceIsReachableAndReturnError:")) : NULL;
	const char *types = method != NULL ? method_getTypeEncoding(method) : NULL;

	if (types == NULL || strcmp(types, REACHABLE_TYPES) != 0) {
		say("locationd: NSURL's checkResourceIsReachableAndReturnError: is %s: bundle paths are left unchecked\n",
		    types == NULL ? "not there" : types);
		return;
	}
	original_reachable = method_getImplementation(method);
	method_setImplementation(method, (IMP)reachable);
	say("locationd: a directory URL is reachable only when it leads to a directory: no client's bundle path that leads "
	    "nowhere crashes locationd\n");
}

/* ---- locationd's own CPU, watched (see the top) ---- */
#define WATCH_SECONDS           30
#define SPIN_MS                 20000   /* of CPU in one window: a spin (idle here: under 1 s; round 4: 27-29.8 s) */
#define SPINS_TO_END            2       /* such windows in a row end locationd */
#define SUMMARY_WINDOWS         4       /* otherwise one line every 2 minutes */
#define THREADS_KEPT            512
#define FRAMES                  12
#define SAMPLES                 3
#define USER_VA                 0x0000000fffffffffULL   /* a code or stack address without its authentication bits */

static mach_port_t main_thread = MACH_PORT_NULL;
static volatile int main_queue_ran = 1;

static struct {
	uint64_t id, us;
	unsigned round;
} seen[THREADS_KEPT];

struct sample {
	uint64_t pc, lr, ret[FRAMES];
	int frames;
};

static uint64_t
process_us(void)
{
	struct rusage ru;

	getrusage(RUSAGE_SELF, &ru);
	return (uint64_t)(ru.ru_utime.tv_sec + ru.ru_stime.tv_sec) * 1000000 + (uint64_t)(ru.ru_utime.tv_usec + ru.ru_stime.tv_usec);
}

static bool
read_word(uint64_t addr, uint64_t *word)
{
	vm_size_t got = 0;

	if (addr == 0 || (addr & 7) != 0) {
		return false;
	}
	return vm_read_overwrite(mach_task_self(), (vm_address_t)addr, 8, (vm_address_t)word, &got) == KERN_SUCCESS && got == 8;
}

/* the thread's pc, lr and frame chain, read while it is held: no lock is taken meanwhile (no dladdr, no malloc) */
static bool
sample_thread(thread_act_t thread, struct sample *s)
{
	arm_thread_state64_t state;
	mach_msg_type_number_t count = ARM_THREAD_STATE64_COUNT;
	uint64_t fp = 0, next, ret;

	memset(s, 0, sizeof(*s));
	if (thread_suspend(thread) != KERN_SUCCESS) {
		return false;
	}
	if (thread_get_state(thread, ARM_THREAD_STATE64, (thread_state_t)&state, &count) == KERN_SUCCESS) {
#if defined(__DARWIN_OPAQUE_ARM_THREAD_STATE64) && __DARWIN_OPAQUE_ARM_THREAD_STATE64
		s->pc = (uint64_t)(uintptr_t)state.__opaque_pc & USER_VA;
		s->lr = (uint64_t)(uintptr_t)state.__opaque_lr & USER_VA;
		fp = (uint64_t)(uintptr_t)state.__opaque_fp & USER_VA;
#else
		s->pc = state.__pc & USER_VA;
		s->lr = state.__lr & USER_VA;
		fp = state.__fp & USER_VA;
#endif
		while (s->frames < FRAMES && read_word(fp, &next) && read_word(fp + 8, &ret) && (ret &= USER_VA) != 0) {
			s->ret[s->frames++] = ret;
			next &= USER_VA;
			if (next <= fp || next - fp > (1u << 20)) {
				break;
			}
			fp = next;
		}
	}
	thread_resume(thread);
	return s->pc != 0;
}

/* "image 0xADDRESS", the address as the image's own file has it (ipsw macho a2s / dyld a2s) */
static void
where(uint64_t addr, char *out, size_t size)
{
	Dl_info info;
	const char *base;
	intptr_t slide = 0;
	uint32_t i;

	if (addr == 0 || dladdr((const void *)(uintptr_t)addr, &info) == 0 || info.dli_fbase == NULL || info.dli_fname == NULL) {
		snprintf(out, size, "0x%llx", (unsigned long long)addr);
		return;
	}
	base = strrchr(info.dli_fname, '/');
	base = base != NULL ? base + 1 : info.dli_fname;
	for (i = 0; i < _dyld_image_count(); i++) {
		if ((const void *)_dyld_get_image_header(i) == info.dli_fbase) {
			slide = _dyld_get_image_vmaddr_slide(i);
			break;
		}
	}
	snprintf(out, size, "%.28s 0x%llx", base, (unsigned long long)(addr - (uint64_t)slide));
}

static void
tell_sample(const char *what, int k, const struct sample *s)
{
	char line[260], one[64];
	size_t used;
	int i;

	where(s->pc, one, sizeof(one));
	used = (size_t)snprintf(line, sizeof(line), "locationd: %s sample %d: pc %s, lr ", what, k, one);
	where(s->lr, one, sizeof(one));
	snprintf(line + used, sizeof(line) - used, "%s", one);
	say("%s\n", line);
	for (i = 0; i < s->frames; i += 4) {
		int j;

		used = (size_t)snprintf(line, sizeof(line), "locationd: %s sample %d: frames %d-%d:", what, k, i, i + 3);
		for (j = i; j < s->frames && j < i + 4 && used < sizeof(line); j++) {
			where(s->ret[j], one, sizeof(one));
			used += (size_t)snprintf(line + used, sizeof(line) - used, " %s", one);
		}
		say("%s\n", line);
	}
}

/* the busiest thread: its name, its dispatch queue, three looks at its stack */
static void
tell_thread_n(const char *what, thread_act_t thread, uint64_t ms, int samples)
{
	thread_identifier_info_data_t ident;
	mach_msg_type_number_t count = THREAD_IDENTIFIER_INFO_COUNT;
	char name[64] = "", label[64] = "";
	pthread_t pt = pthread_from_mach_thread_np(thread);
	struct sample s[SAMPLES];
	uint64_t queue;
	vm_size_t got;
	int k, taken;

	if (pt != NULL) {
		pthread_getname_np(pt, name, sizeof(name));
	}
	if (thread_info(thread, THREAD_IDENTIFIER_INFO, (thread_info_t)&ident, &count) == KERN_SUCCESS && ident.dispatch_qaddr != 0 &&
	    read_word(ident.dispatch_qaddr, &queue) && (queue &= USER_VA) != 0) {
		const char *text = dispatch_queue_get_label((dispatch_queue_t)(uintptr_t)queue);

		if (text != NULL && vm_read_overwrite(mach_task_self(), (vm_address_t)text, sizeof(label) - 1, (vm_address_t)label, &got) !=
		    KERN_SUCCESS) {
			label[0] = 0;
		}
		label[sizeof(label) - 1] = 0;
	}
	say("locationd: %s thread '%s' on queue '%s': %llu ms of CPU in %d s\n", what, name, label, (unsigned long long)ms, WATCH_SECONDS);
	for (taken = 0; taken < samples && taken < SAMPLES && sample_thread(thread, &s[taken]); taken++) {
		usleep(150000);
	}
	for (k = 0; k < taken; k++) {
		tell_sample(what, k + 1, &s[k]);
	}
}

static void
tell_thread(const char *what, thread_act_t thread, uint64_t ms)
{
	tell_thread_n(what, thread, ms, SAMPLES);
}

static void
main_queue_answers(void *context)
{
	(void)context;
	main_queue_ran = 1;
}

#define HELD_TO_END     2       /* (12-10) watch windows with the main queue held, in a row */

static void *
watch_cpu(void *unused)
{
	uint64_t last = process_us(), now, ms, window_ms = 0, hot_us;
	unsigned round = 0;
	int spins = 0, stalls = 0, held_rounds = 0;
	thread_act_t self = mach_thread_self();

	(void)unused;
	pthread_setname_np("hakios.cpuwatch");
	say("locationd: CPU watch: every %d s; %d ms of CPU in one window is a spin, %d in a row end locationd\n", WATCH_SECONDS,
	    SPIN_MS, SPINS_TO_END);
	for (;;) {
		thread_act_array_t threads = NULL;
		mach_msg_type_number_t n = 0, i;
		thread_act_t hot = MACH_PORT_NULL;
		bool queue_held;

		sleep(WATCH_SECONDS);
		round++;
		now = process_us();
		ms = (now - last) / 1000;
		last = now;
		window_ms += ms;
		queue_held = !main_queue_ran;
		hot_us = 0;
		if (task_threads(mach_task_self(), &threads, &n) != KERN_SUCCESS) {
			n = 0;
		}
		for (i = 0; i < n; i++) {
			thread_basic_info_data_t basic;
			thread_identifier_info_data_t ident;
			mach_msg_type_number_t count = THREAD_BASIC_INFO_COUNT, count2 = THREAD_IDENTIFIER_INFO_COUNT;
			uint64_t us, delta;
			unsigned j, free_slot = THREADS_KEPT;

			if (threads[i] == self || thread_info(threads[i], THREAD_BASIC_INFO, (thread_info_t)&basic, &count) != KERN_SUCCESS ||
			    thread_info(threads[i], THREAD_IDENTIFIER_INFO, (thread_info_t)&ident, &count2) != KERN_SUCCESS) {
				continue;
			}
			us = (uint64_t)(basic.user_time.seconds + basic.system_time.seconds) * 1000000 +
			    (uint64_t)(basic.user_time.microseconds + basic.system_time.microseconds);
			for (j = 0; j < THREADS_KEPT && seen[j].id != ident.thread_id; j++) {
				if (seen[j].id == 0 && free_slot == THREADS_KEPT) {
					free_slot = j;
				}
			}
			delta = us;
			if (j < THREADS_KEPT) {
				delta = us >= seen[j].us ? us - seen[j].us : 0;
			} else if ((j = free_slot) < THREADS_KEPT) {
				seen[j].id = ident.thread_id;
			}
			if (j < THREADS_KEPT) {
				seen[j].us = us;
				seen[j].round = round;
			}
			if (delta > hot_us) {
				hot_us = delta;
				hot = threads[i];
			}
		}
		for (i = 0; i < THREADS_KEPT; i++) {
			if (seen[i].id != 0 && seen[i].round != round) {
				seen[i].id = 0;         /* (a thread that is gone) */
			}
		}
		if (ms >= SPIN_MS) {
			spins++;
			say("locationd: SPIN %d: %llu ms of CPU in %d s (an idle locationd: under 1000)\n", spins, (unsigned long long)ms,
			    WATCH_SECONDS);
			if (hot != MACH_PORT_NULL) {
				tell_thread(spins >= SPINS_TO_END ? "spin, last" : "spin", hot, hot_us / 1000);
			}
		} else {
			spins = 0;
		}
		if (queue_held && stalls < 4) {
			stalls++;
			say("locationd: the main queue has not run a block sent %d s ago\n", WATCH_SECONDS);
			if (main_thread != MACH_PORT_NULL) {
				tell_thread("held main", main_thread, 0);
			}
			if (stalls == 1) {      /* (12-08 diagnostic) who holds the silo the main thread waits for */
				say("locationd: held: the other %u threads, one look each\n", (unsigned)n);
				for (i = 0; i < n; i++) {
					if (threads[i] != self && threads[i] != main_thread) {
						tell_thread_n("held, other", threads[i], 0, 1);
					}
				}
			}
		}
		for (i = 0; i < n; i++) {
			mach_port_deallocate(mach_task_self(), threads[i]);
		}
		if (threads != NULL) {
			vm_deallocate(mach_task_self(), (vm_address_t)threads, n * sizeof(threads[0]));
		}
		if (spins >= SPINS_TO_END) {
			say("locationd: spinning for %d s: it ends here (_exit 0); launchd starts it again on the next client's message\n",
			    SPINS_TO_END * WATCH_SECONDS);
			_exit(0);
		}
		/*
		 * (12-10) A main queue held HELD_TO_END windows in a row ends locationd as a spin does. kernel.wlwait2-1210 saw
		 * what holds it: a workloop with sync waiters and no owner, no servicer and no thread request -- nothing will ever
		 * run it, and every client that asks locationd anything (assistantd: Siri, CoreMotion: games) waits with it for good.
		 * A fresh locationd has always run normally.
		 */
		held_rounds = queue_held ? held_rounds + 1 : 0;
		if (held_rounds >= HELD_TO_END) {
			say("locationd: main queue held for %d s: it ends here (_exit 0); launchd starts it again on the next client's message\n",
			    held_rounds * WATCH_SECONDS);
			_exit(0);
		}
		if (!queue_held) {
			main_queue_ran = 0;
			dispatch_async_f(dispatch_get_main_queue(), NULL, main_queue_answers);
		}
		if (round % SUMMARY_WINDOWS == 0) {
			say("locationd: CPU watch: %llu ms of CPU in the last %d s, main queue %s\n", (unsigned long long)window_ms,
			    SUMMARY_WINDOWS * WATCH_SECONDS, queue_held ? "HELD" : "answers");
			window_ms = 0;
		}
	}
	return NULL;
}

/*
 * (2026-12-14) The held main queue, looked at every QUEUE_LOOK_SECONDS: an app that asks locationd anything as it starts
 * (Bilibili: CLClientGetAuthorizationStatus... from its launch, synchronously, on its main thread) waits with it, and the
 * watchdog ends such an app after ~20 s -- the 60 s of the CPU watch above came too late (owner's phone 12-14: Bilibili
 * killed twice, 0x8badf00d, never past its splash screen). Ended here once the main queue has not run a block for
 * QUEUE_HELD_TO_END looks in a row AND the main thread took no CPU meanwhile (the fan-in deadlock's signature: it waits;
 * a main queue merely busy -- locationd's own start-up -- has its thread working). launchd starts locationd again on the
 * next client's message, and the waiting clients get their answer (an error) at once.
 */
#define QUEUE_LOOK_SECONDS      4
#define QUEUE_HELD_TO_END       2       /* looks in a row: ~8 s */
#define QUEUE_IDLE_US           50000   /* the main thread's CPU over those looks under this: it waits, it does not work */

static volatile int queue_look_ran;

static void
queue_look_answers(void *context)
{
	(void)context;
	queue_look_ran = 1;
}

static uint64_t
thread_cpu_us(thread_act_t thread)
{
	thread_basic_info_data_t basic;
	mach_msg_type_number_t count = THREAD_BASIC_INFO_COUNT;

	if (thread == MACH_PORT_NULL || thread_info(thread, THREAD_BASIC_INFO, (thread_info_t)&basic, &count) != KERN_SUCCESS) {
		return UINT64_MAX;
	}
	return (uint64_t)(basic.user_time.seconds + basic.system_time.seconds) * 1000000 +
	    (uint64_t)(basic.user_time.microseconds + basic.system_time.microseconds);
}

static void *
watch_queue(void *unused)
{
	int held = 0;
	bool answered_once = false;     /* (judged only once the main queue has run a block: never its start-up) */
	uint64_t cpu_at_first = 0;

	(void)unused;
	pthread_setname_np("hakios.queuewatch");
	say("locationd: main queue watch: every %d s; held %d looks in a row with its thread idle ends locationd\n",
	    QUEUE_LOOK_SECONDS, QUEUE_HELD_TO_END);
	queue_look_ran = 0;
	dispatch_async_f(dispatch_get_main_queue(), NULL, queue_look_answers);
	for (;;) {
		sleep(QUEUE_LOOK_SECONDS);
		if (queue_look_ran) {
			answered_once = true;
			held = 0;
			queue_look_ran = 0;
			dispatch_async_f(dispatch_get_main_queue(), NULL, queue_look_answers);
			continue;
		}
		/* (the block sent is still waiting: no other is sent) */
		if (!answered_once) {
			continue;
		}
		if (held++ == 0) {
			cpu_at_first = thread_cpu_us(main_thread);
			continue;
		}
		if (held >= QUEUE_HELD_TO_END) {
			uint64_t now = thread_cpu_us(main_thread);

			if (now != UINT64_MAX && cpu_at_first != UINT64_MAX && now - cpu_at_first < QUEUE_IDLE_US) {
				say("locationd: main queue held for %d s, its thread idle (%llu us of CPU): it ends here (_exit 0); launchd "
				    "starts it again on the next client's message\n", held * QUEUE_LOOK_SECONDS,
				    (unsigned long long)(now - cpu_at_first));
				tell_thread("held main, ending", main_thread, 0);
				_exit(0);
			}
			/* (busy, not waiting: looked at again from here) */
			held = 1;
			cpu_at_first = now;
		}
	}
	return NULL;
}

static void
start_cpu_watch(void)
{
	pthread_attr_t attr;
	pthread_t thread;

	main_thread = mach_thread_self();       /* (the constructor runs on the main thread) */
	pthread_attr_init(&attr);
	pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
	if (pthread_create(&thread, &attr, watch_cpu, NULL) != 0) {
		say("locationd: CPU watch not started: %s\n", strerror(errno));
	}
	if (pthread_create(&thread, &attr, watch_queue, NULL) != 0) {
		say("locationd: main queue watch not started: %s\n", strerror(errno));
	}
	pthread_attr_destroy(&attr);
}

/*
 * (2026-12-09, todo "locationd early crash") locationd ends by signal 11 in its first ~2 minutes, up to 3 times a boot:
 * pc libdispatch _dispatch_lane_serial_drain+0xec (24A437 0x1aef746e4), far 0xf000000000000066 -- the vtable of an item
 * taken off a serial queue (x25) failed its pointer authentication: the item was freed or overwritten before it ran.
 * Which queue (which silo) and what the item holds decide where to look, so a crash says them first: the thread's
 * queue label, the registers, the item's first words (read safely), the frame chain. Then the signal is taken again
 * with the default action, so the kernel's crash line and launchd's restart are as before.
 */
static void signal_default(int signal);

static void
crash_say(int signal, siginfo_t *info, void *context)
{
	ucontext_t *uc = context;
	thread_identifier_info_data_t ident;
	mach_msg_type_number_t count = THREAD_IDENTIFIER_INFO_COUNT;
	char label[64] = "", one[64];
	uint64_t queue, w[6] = { 0 }, fp, ret;
	vm_size_t got;
	int i;

	if (uc == NULL || uc->uc_mcontext == NULL) {
		goto out;
	}
	queue = 0;
	if (thread_info(mach_thread_self(), THREAD_IDENTIFIER_INFO, (thread_info_t)&ident, &count) == KERN_SUCCESS &&
	    ident.dispatch_qaddr != 0 && read_word(ident.dispatch_qaddr, &queue) && (queue &= USER_VA) != 0) {
		/* (the current queue's label: a plain field read in libdispatch, no lock) */
		const char *text = dispatch_queue_get_label(DISPATCH_CURRENT_QUEUE_LABEL);

		if (text != NULL && vm_read_overwrite(mach_task_self(), (vm_address_t)text, sizeof(label) - 1, (vm_address_t)label,
		    &got) != KERN_SUCCESS) {
			label[0] = 0;
		}
		label[sizeof(label) - 1] = 0;
	}
	_STRUCT_ARM_THREAD_STATE64 *ss = &uc->uc_mcontext->__ss;
	where(__darwin_arm_thread_state64_get_pc(*ss), one, sizeof(one));
	say("locationd: CRASH signal %d at %s, far 0x%llx, queue %#llx '%s'\n", signal, one,
	    (unsigned long long)(uintptr_t)info->si_addr, (unsigned long long)queue, label);
	for (i = 19; i <= 28; i += 3) {
		say("locationd: CRASH x%d %#llx x%d %#llx x%d %#llx\n", i, (unsigned long long)ss->__x[i], i + 1,
		    (unsigned long long)ss->__x[i + 1], i + 2, (unsigned long long)(i + 2 <= 28 ? ss->__x[i + 2] : 0));
	}
	for (i = 0; i < 6; i++) {
		(void)read_word((ss->__x[25] & USER_VA) + 8 * (uint64_t)i, &w[i]);
	}
	say("locationd: CRASH item x25 words %#llx %#llx %#llx %#llx %#llx %#llx\n", (unsigned long long)w[0],
	    (unsigned long long)w[1], (unsigned long long)w[2], (unsigned long long)w[3], (unsigned long long)w[4],
	    (unsigned long long)w[5]);
	fp = __darwin_arm_thread_state64_get_fp(*ss) & USER_VA;
	for (i = 0; i < 12 && fp != 0 && read_word(fp + 8, &ret); i++) {
		where(ret & USER_VA, one, sizeof(one));
		say("locationd: CRASH frame %d %s\n", i, one);
		if (!read_word(fp, &fp)) {
			break;
		}
		fp &= USER_VA;
	}
out:
	signal_default(signal);
}

static void
signal_default(int signal)
{
	struct sigaction sa;

	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = SIG_DFL;
	sigaction(signal, &sa, NULL);       /* (returning re-runs the faulting instruction: the default action this time) */
}

static void
catch_crashes(void)
{
	struct sigaction sa;

	memset(&sa, 0, sizeof(sa));
	sa.sa_sigaction = crash_say;
	sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
	sigaction(SIGSEGV, &sa, NULL);
	sigaction(SIGBUS, &sa, NULL);
}

/*
 * (2026-12-16, issue #10) Each silo gets a serial queue of its own. +[CLSilo setGlobalConfiguration:] (LocationSupport,
 * 24A437) keeps one thing, "NameToCohortMap": silo name -> cohort number, "default" for every name not in it. A silo
 * that finds its name there (-[CLDispatchSilo initWithIdentifier:]) has its queue target a serial queue shared by the
 * whole cohort, "Cohort:N"; one that does not targets the global queue. Here nearly every silo lands on "Cohort:0", and
 * every crash above is on that queue: the record of a dispatch_sync waiter still on it after the waiter has left, so
 * its stack is drained as an item (signal 11 at pc 0x200 or 0, signal 5 or 10: 1 to 6 times a boot, owner's and
 * tester's phones). Why the shared queue loses a waiter under this kernel is NOT known; without it there is no queue
 * that many silos' waiters share.
 * Cohorts only save threads, and silos in one cohort can never dispatch_sync to each other (it would wait for itself).
 * With them goes what makes them, the feature CoreLocation/CLAutoCohort: -[CLDispatchSilo intendToSync] wants every sync
 * to go to a lower cohort, and when one does not it writes the pair down and ends locationd (_Exit) for a better map at
 * the next start. Left on without cohorts, every first sync ended it: 78 starts in one boot, every ~3 s, Maps killed by
 * the watchdog (test boot, 2026-12-16). +[CLAutoCohortUtilities autoCohortingEnabled] says no, and that check is skipped.
 */
static id
no_cohorts(Class self, SEL sel)
{
	(void)self;
	(void)sel;
	return nil;             /* (read only for its NameToCohortMap: nil's is nil, as for a name that has no cohort) */
}

static bool
no_auto_cohorts(Class self, SEL sel)
{
	(void)self;
	(void)sel;
	return false;
}

static Method
class_method(const char *class, const char *selector, const char *types)
{
	Class c = objc_getClass(class);
	Method method = c != Nil ? class_getClassMethod(c, sel_registerName(selector)) : NULL;
	const char *has = method != NULL ? method_getTypeEncoding(method) : NULL;

	if (has != NULL && strcmp(has, types) == 0) {
		return method;
	}
	say("locationd: +[%s %s] is %s: the silos keep their shared queues\n", class, selector, has == NULL ? "not there" : has);
	return NULL;
}

static void
separate_silos(void)
{
	/* both or neither: without the second, the first ends locationd at its first sync */
	Method configuration = class_method("CLSilo", "globalConfiguration", "@16@0:8");
	Method automatic = class_method("CLAutoCohortUtilities", "autoCohortingEnabled", "B16@0:8");

	if (configuration == NULL || automatic == NULL) {
		return;
	}
	method_setImplementation(automatic, (IMP)no_auto_cohorts);
	method_setImplementation(configuration, (IMP)no_cohorts);
	say("locationd: no cohorts: each silo has a queue of its own\n");
}

__attribute__((constructor))
static void
locationd_silo_init(void)
{
	const char *name = getprogname();
	Class signer;
	Method method;
	const char *types;

	if (name == NULL || strcmp(name, "locationd") != 0) {
		return;
	}
	console = open("/dev/console", O_WRONLY | O_NOCTTY | O_CLOEXEC);
	catch_crashes();
	start_cpu_watch();
	separate_silos();
	guard_bundle_paths();
	signer = objc_getClass("CLMescalSigner");
	method = signer != Nil ? class_getInstanceMethod(signer, sel_registerName("initInSilo:")) : NULL;
	types = method != NULL ? method_getTypeEncoding(method) : NULL;
	if (types == NULL || strcmp(types, INIT_IN_SILO_TYPES) != 0) {
		say("locationd: %s: the Mescal signer is left as it is\n", signer == Nil ? "no CLMescalSigner" : method == NULL ?
		    "CLMescalSigner has no initInSilo:" : "CLMescalSigner's initInSilo: is not -(id)initInSilo:(id)");
		return;
	}
	original_init_in_silo = method_getImplementation(method);
	method_setImplementation(method, (IMP)init_in_silo);
	say("locationd: CLMescalSigner's initInSilo: returns nil at once: no SAP setup with fairplayd, which never answers here\n");
}
