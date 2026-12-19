/*
 * libhakios-stacks.dylib (2026-12-07, DIAGNOSTIC images only; inject.conf names the process, e.g. Jetpack Joyride "jetpack"):
 * what a stuck app's threads are doing, with names. 45 s and 75 s after the start, every other thread is suspended for a
 * moment and its frame chain walked; each frame named by dladdr (image + nearest symbol + offset). On /dev/console:
 *   "stacks: jetpack[pid] look N: thread T 'name' state S cpu U ms"   then   "stacks:   #i 0xADDR image symbol+off"
 * Jetpack Joyride sits at ~40% of its loading screen for good, drawing 60 fps, no GL errors, worker threads idle: what
 * does its loader wait for (iCloud key-value store? Game Center? a download?).
 */
#include <dlfcn.h>
#include <fcntl.h>
#include <mach/mach.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

extern int proc_name(int pid, void *buf, uint32_t size);

static int console = -1;
static char me[64];

static void vsay(const char *fmt, va_list ap)
{
	char line[400];
	int n = vsnprintf(line, sizeof(line) - 1, fmt, ap);
	if (n < 0) return;
	if (n > (int)sizeof(line) - 2) n = (int)sizeof(line) - 2;
	line[n++] = '\n';
	if (console < 0) console = open("/dev/console", O_WRONLY | O_NOCTTY | O_NONBLOCK);
	if (console >= 0) (void)write(console, line, (size_t)n);
}

static void say(const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	vsay(fmt, ap);
	va_end(ap);
}

/* (21:30) for stacks_hooks.m */
void hakios_stacks_say(const char *fmt, ...);
void hakios_stacks_say(const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	vsay(fmt, ap);
	va_end(ap);
}

#define STRIP(a) ((a) & 0x0000007fffffffffULL)

static void frame(int i, uint64_t pc)
{
	Dl_info info;
	pc = STRIP(pc);
	if (dladdr((void *)pc, &info) && info.dli_fname) {
		const char *img = strrchr(info.dli_fname, '/');
		img = img ? img + 1 : info.dli_fname;
		if (info.dli_sname)
			say("stacks:   #%d 0x%llx %s %s+%llu", i, pc, img, info.dli_sname, pc - (uint64_t)info.dli_saddr);
		else
			say("stacks:   #%d 0x%llx %s +0x%llx", i, pc, img, pc - (uint64_t)info.dli_fbase);
	} else {
		say("stacks:   #%d 0x%llx ?", i, pc);
	}
}

static void look(int n)
{
	thread_act_array_t threads;
	mach_msg_type_number_t count;
	mach_port_t self = mach_thread_self();
	if (task_threads(mach_task_self(), &threads, &count) != KERN_SUCCESS) return;
	say("stacks: %s[%d] look %d: %u threads", me, getpid(), n, count);
	for (mach_msg_type_number_t t = 0; t < count; t++) {
		thread_t th = threads[t];
		if (th == self) continue;
		char name[64] = "";
		pthread_t pt = pthread_from_mach_thread_np(th);
		uint64_t lo = 0, hi = 0;
		if (pt) {
			pthread_getname_np(pt, name, sizeof(name));
			hi = (uint64_t)pthread_get_stackaddr_np(pt);
			lo = hi - pthread_get_stacksize_np(pt);
		}
		struct thread_basic_info bi;
		mach_msg_type_number_t bc = THREAD_BASIC_INFO_COUNT;
		int state = -1;
		uint64_t cpu = 0;
		if (thread_info(th, THREAD_BASIC_INFO, (thread_info_t)&bi, &bc) == KERN_SUCCESS) {
			state = bi.run_state;
			cpu = (uint64_t)bi.user_time.seconds * 1000 + bi.user_time.microseconds / 1000 +
			    (uint64_t)bi.system_time.seconds * 1000 + bi.system_time.microseconds / 1000;
		}
		if (thread_suspend(th) != KERN_SUCCESS) continue;
		arm_thread_state64_t ts;
		mach_msg_type_number_t sc = ARM_THREAD_STATE64_COUNT;
		uint64_t pcs[40];
		int npc = 0;
		if (thread_get_state(th, ARM_THREAD_STATE64, (thread_state_t)&ts, &sc) == KERN_SUCCESS) {
			pcs[npc++] = STRIP(arm_thread_state64_get_pc(ts));
			pcs[npc++] = STRIP(arm_thread_state64_get_lr(ts));
			uint64_t fp = STRIP(arm_thread_state64_get_fp(ts));
			while (npc < 40 && fp && (fp & 7) == 0 && (hi == 0 || (fp >= lo && fp + 16 <= hi))) {
				uint64_t next = ((uint64_t *)fp)[0], ret = ((uint64_t *)fp)[1];
				if (ret == 0) break;
				pcs[npc++] = STRIP(ret);
				if (STRIP(next) <= fp) break;
				fp = STRIP(next);
			}
		}
		thread_resume(th);
		say("stacks: thread %u '%s' state %d cpu %llu ms, %d frames", t, name, state, cpu, npc);
		for (int i = 0; i < npc; i++) frame(i, pcs[i]);
	}
	for (mach_msg_type_number_t t = 0; t < count; t++) mach_port_deallocate(mach_task_self(), threads[t]);
	vm_deallocate(mach_task_self(), (vm_address_t)threads, count * sizeof(thread_t));
	mach_port_deallocate(mach_task_self(), self);
}

static void look_main(int k)
{
	thread_act_array_t threads;
	mach_msg_type_number_t count;
	if (task_threads(mach_task_self(), &threads, &count) != KERN_SUCCESS || count == 0) return;
	thread_t th = threads[0];       /* the main thread is the first */
	arm_thread_state64_t ts;
	mach_msg_type_number_t sc = ARM_THREAD_STATE64_COUNT;
	uint64_t pcs[24];
	int npc = 0;
	pthread_t pt = pthread_from_mach_thread_np(th);
	uint64_t lo = 0, hi = 0;
	if (pt) {
		hi = (uint64_t)pthread_get_stackaddr_np(pt);
		lo = hi - pthread_get_stacksize_np(pt);
	}
	if (thread_suspend(th) == KERN_SUCCESS) {
		if (thread_get_state(th, ARM_THREAD_STATE64, (thread_state_t)&ts, &sc) == KERN_SUCCESS) {
			pcs[npc++] = STRIP(arm_thread_state64_get_pc(ts));
			pcs[npc++] = STRIP(arm_thread_state64_get_lr(ts));
			uint64_t fp = STRIP(arm_thread_state64_get_fp(ts));
			while (npc < 24 && fp && (fp & 7) == 0 && (hi == 0 || (fp >= lo && fp + 16 <= hi))) {
				uint64_t next = ((uint64_t *)fp)[0], ret = ((uint64_t *)fp)[1];
				if (ret == 0) break;
				pcs[npc++] = STRIP(ret);
				if (STRIP(next) <= fp) break;
				fp = STRIP(next);
			}
		}
		thread_resume(th);
	}
	say("stacks: %s main sample %d, %d frames", me, k, npc);
	for (int i = 0; i < npc && i < 12; i++) frame(i, pcs[i]);
	for (mach_msg_type_number_t t = 0; t < count; t++) mach_port_deallocate(mach_task_self(), threads[t]);
	vm_deallocate(mach_task_self(), (vm_address_t)threads, count * sizeof(thread_t));
}

static void *sampler(void *arg)
{
	(void)arg;
	pthread_setname_np("hakios-stacks");
	sleep(45);
	look(1);
	sleep(30);
	look(2);
	/* (22:55) then only the main thread, 20 times 0.5 s apart: where a slow game spends its frames */
	for (int k = 0; k < 20; k++) {
		usleep(500000);
		look_main(k);
	}
	return NULL;
}

__attribute__((constructor)) static void start(void)
{
	if (console < 0) console = open("/dev/console", O_WRONLY | O_NOCTTY | O_NONBLOCK);
	if (proc_name(getpid(), me, sizeof(me)) <= 0) strcpy(me, "?");
	pthread_t t;
	pthread_attr_t a;
	pthread_attr_init(&a);
	pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
	pthread_create(&t, &a, sampler, NULL);
	say("stacks: %s[%d] sampler armed (45 s, 75 s)", me, getpid());
}
