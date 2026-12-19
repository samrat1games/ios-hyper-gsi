/*
 * How long each CPU has been idle, from the scheduler's own bookkeeping (recount: every idle entry
 * and exit is stamped), and which cluster a CPU is in (MPIDR Aff2).
 */
#include <kern/processor.h>
#include <kern/recount.h>
#include <kern/sched_prim.h>
#include <kern/task.h>
#include <kern/thread.h>
#include <machine/machine_routines.h>

/*
 * (popsicle, 2026-11-25, r4-perf; board/cputop.c) kernel_task's threads that took the most CPU since the last call, threads of
 * one name together (the presenter's helpers, thread calls): " name ms" each into `line`, the busiest first, at most `shown`.
 * kernel_task took 0.57 of a core on a still screen and nothing said which of its threads. Each thread's time is kept by its id.
 */
#define KTOP_THREADS    768
#define KTOP_NAMES      48

static struct {
	uint64_t id, total;
} ktop_was[KTOP_THREADS], ktop_now[KTOP_THREADS];
static unsigned ktop_was_count;
static struct {
	char     name[24];
	uint64_t took;
} ktop_named[KTOP_NAMES];

void hakios_kernel_threads_top(char *line, size_t size, unsigned shown);
void
hakios_kernel_threads_top(char *line, size_t size, unsigned shown)
{
	thread_t thread;
	unsigned now_count = 0, named = 0, j;
	size_t at = 0;

	line[0] = '\0';
	task_lock(kernel_task);
	queue_iterate(&kernel_task->threads, thread, thread_t, task_threads) {
		char name[MAXTHREADNAMESIZE] = "";
		uint64_t total, took, id = thread_tid(thread);
		spl_t s;

		if (now_count >= KTOP_THREADS) {
			break;
		}
		s = splsched();
		thread_lock(thread);
		total = recount_thread_time_mach(thread);
		thread_unlock(thread);
		splx(s);
		took = total;
		for (j = 0; j < ktop_was_count; j++) {
			if (ktop_was[j].id == id) {
				took = total >= ktop_was[j].total ? total - ktop_was[j].total : 0;
				break;
			}
		}
		ktop_now[now_count].id = id;
		ktop_now[now_count].total = total;
		now_count++;
		if (took == 0) {
			continue;
		}
		thread_get_thread_name(thread, name);
		if (name[0] == '\0') {
			/*
			 * (12-07) unnamed: told apart by the function it waits to go on in (its continuation; ?0 = none, blocked in
			 * place), unslid: `nm` of the kernel names it. "(no name)" had 5 s of 30 on a still screen.
			 */
			snprintf(name, sizeof(name), "?%llx", (unsigned long long)VM_KERNEL_UNSLIDE((vm_offset_t)thread->continuation));
		}
		if (strncmp(name, "idle #", 6) == 0 || (thread->state & TH_IDLE)) {
			continue;       /* (12-07) the idle threads filled the line: what works is what is wanted */
		}
		for (j = 0; j < named && strncmp(ktop_named[j].name, name, sizeof(ktop_named[j].name) - 1) != 0; j++) {
		}
		if (j == named) {
			if (named == KTOP_NAMES) {
				continue;
			}
			strlcpy(ktop_named[j].name, name, sizeof(ktop_named[j].name));
			ktop_named[j].took = 0;
			named++;
		}
		ktop_named[j].took += took;
	}
	task_unlock(kernel_task);
	bcopy(ktop_now, ktop_was, sizeof(ktop_now[0]) * now_count);
	ktop_was_count = now_count;
	/* the `shown` busiest, by selection */
	for (unsigned k = 0; k < shown && k < named && at + 1 < size; k++) {
		unsigned best = k;
		uint64_t ns;

		for (j = k + 1; j < named; j++) {
			best = ktop_named[j].took > ktop_named[best].took ? j : best;
		}
		if (best != k) {
			char name[24];
			uint64_t took = ktop_named[k].took;

			strlcpy(name, ktop_named[k].name, sizeof(name));
			strlcpy(ktop_named[k].name, ktop_named[best].name, sizeof(ktop_named[k].name));
			ktop_named[k].took = ktop_named[best].took;
			strlcpy(ktop_named[best].name, name, sizeof(ktop_named[best].name));
			ktop_named[best].took = took;
		}
		absolutetime_to_nanoseconds(ktop_named[k].took, &ns);
		at += (size_t)snprintf(line + at, size - at, " %s:%llu", ktop_named[k].name, ns / NSEC_PER_MSEC);
	}
}

uint64_t hakios_cpu_idle_mach(int cpu);
uint64_t
hakios_cpu_idle_mach(int cpu)
{
	processor_t p = cpu_to_processor(cpu);
	struct recount_usage usage;
	uint64_t idle = 0;

	if (p == PROCESSOR_NULL) {
		return 0;
	}
	recount_processor_usage(&p->pr_recount, &usage, &idle);
	return idle;
}

/*
 * The calling thread bound to a CPU that is up and not parked, and running on it (board/cputop.c, to see its clock); false
 * and left as it was if there is none. cpu -1: bound to none again.
 */
bool hakios_cpu_run_on(int cpu);
bool
hakios_cpu_run_on(int cpu)
{
	processor_t p = cpu >= 0 ? cpu_to_processor(cpu) : PROCESSOR_NULL;

	if (cpu >= 0 && (p == PROCESSOR_NULL || p->state < PROCESSOR_IDLE || !p->is_recommended)) {
		return false;
	}
	thread_bind(p);
	if (p != PROCESSOR_NULL) {
		thread_block(THREAD_CONTINUE_NULL);     /* (onto it) */
	}
	return true;
}

int hakios_cpu_cluster(int cpu);
int
hakios_cpu_cluster(int cpu)
{
	const ml_topology_info_t *topology = ml_get_topology_info();

	if (topology == NULL || cpu < 0 || (unsigned)cpu >= topology->num_cpus) {
		return -1;
	}
	return (int)((topology->cpus[cpu].phys_id >> 16) & 0xff);
}

/*
 * (popsicle 12-10 prof1) A sampling profiler of ONE process (boot-arg prof=NAME; board/cputop.c finds its task each round and
 * prints the result with its own lines). A kernel thread wakes every prof_us (1000) microseconds and asks each other CPU that
 * is not idle (cpu_xcall) where it was interrupted. On a thread of that task it counts: from user space its pc (1) and lr (2,
 * the caller of a leaf), in the kernel the unslid kernel pc (3) and the lr of the thread's user state (4, who made the call).
 * Counted in buckets of 1 << HPROF_SHIFT bytes, keys type << 56 | bucket. Why: backboardd took 3.8 ms of CPU a frame at 118
 * frames a second (13.5 s in 30 s) and the heat that brings parks the fast cores -- which of its code is it?
 */
#include <arm/cpu_data_internal.h>
#include <vm/vm_shared_region_xnu.h>

#define HPROF_SLOTS     8192
#define HPROF_SHIFT     5
#define HPROF_USER_MASK ((1ull << 47) - 1)

static struct {
	uint64_t key;
	uint32_t n;
} hprof_tab[HPROF_SLOTS];
static task_t hprof_task;
static volatile uint32_t hprof_paused;
static uint32_t hprof_stat[8];          /* user, kernel, table full, sent, not sent, not that task, looks, still busy */
static volatile uint32_t hprof_busy[MAX_CPUS];
static uint32_t hprof_us = 1000;
static bool hprof_started;

static void
hprof_add(uint64_t type, uint64_t addr)
{
	uint64_t key = type << 56 | ((addr >> HPROF_SHIFT) & ((1ull << 56) - 1));
	uint32_t h = (uint32_t)((key * 0x9E3779B97F4A7C15ull) >> 40) & (HPROF_SLOTS - 1);

	for (unsigned i = 0; i < 128; i++, h = (h + 1) & (HPROF_SLOTS - 1)) {
		uint64_t k = os_atomic_load(&hprof_tab[h].key, relaxed);

		if (k == 0) {
			if (os_atomic_cmpxchg(&hprof_tab[h].key, 0ull, key, relaxed)) {
				k = key;
			} else {
				k = os_atomic_load(&hprof_tab[h].key, relaxed);
			}
		}
		if (k == key) {
			os_atomic_inc(&hprof_tab[h].n, relaxed);
			return;
		}
	}
	os_atomic_inc(&hprof_stat[2], relaxed);
}

/* (on the sampled CPU, in the interrupt: cpu_int_state = where it was) */
static void
hprof_xcall(void *arg)
{
	unsigned cpu = (unsigned)(uintptr_t)arg - 1;
	thread_t t = current_thread();
	arm_saved_state_t *s = getCpuDatap()->cpu_int_state;

	if (!hprof_paused && s != NULL && hprof_task != TASK_NULL && get_threadtask(t) == hprof_task) {
		if (PSR64_IS_USER(get_saved_state_cpsr(s))) {
			hprof_add(1, get_saved_state_pc(s) & HPROF_USER_MASK);
			hprof_add(2, get_saved_state_lr(s) & HPROF_USER_MASK);
			os_atomic_inc(&hprof_stat[0], relaxed);
		} else {
			arm_saved_state_t *u = t->machine.upcb;

			hprof_add(3, VM_KERNEL_UNSLIDE(get_saved_state_pc(s)) - 0xfffffff000000000ull);
			if (u != NULL && hprof_task != kernel_task) {
				hprof_add(4, get_saved_state_lr(u) & HPROF_USER_MASK);
			}
			os_atomic_inc(&hprof_stat[1], relaxed);
		}
	} else {
		os_atomic_inc(&hprof_stat[5], relaxed);
	}
	if (cpu < MAX_CPUS) {
		hprof_busy[cpu] = 0;
	}
}

static void
hprof_thread(void *arg __unused, wait_result_t w __unused)
{
	for (;;) {
		int me, max;

		delay_for_interval(hprof_us, NSEC_PER_USEC);
		if (hprof_task == TASK_NULL || hprof_paused) {
			continue;
		}
		disable_preemption();
		me = cpu_number();
		max = ml_get_max_cpu_number();
		os_atomic_inc(&hprof_stat[6], relaxed);
		for (int i = 0; i <= max && i < MAX_CPUS; i++) {
			cpu_data_t *cd;
			processor_t p;

			if (i == me || (cd = (cpu_data_t *)CpuDataEntries[i].cpu_data_vaddr) == NULL) {
				continue;
			}
			p = cpu_to_processor(i);
			if (cd->cpu_active_thread == THREAD_NULL || (p != PROCESSOR_NULL && cd->cpu_active_thread == p->idle_thread)) {
				continue;
			}
			if (hprof_busy[i]) {
				os_atomic_inc(&hprof_stat[7], relaxed);
				continue;
			}
			hprof_busy[i] = 1;
			if (cpu_xcall(i, hprof_xcall, (void *)(uintptr_t)(i + 1)) == KERN_SUCCESS) {
				os_atomic_inc(&hprof_stat[3], relaxed);
			} else {
				hprof_busy[i] = 0;
				os_atomic_inc(&hprof_stat[4], relaxed);
			}
		}
		enable_preemption();
	}
}

/* (board/cputop.c) the task to sample (TASK_NULL: none); the sampler starts with the first one */
void hakios_prof_set(task_t task, uint32_t us);
void
hakios_prof_set(task_t task, uint32_t us)
{
	hprof_task = task;
	if (!hprof_started && task != TASK_NULL) {
		thread_t th;

		hprof_us = us >= 100 ? us : 1000;
		hprof_started = true;
		if (kernel_thread_start_priority(hprof_thread, NULL, BASEPRI_PREEMPT_HIGH, &th) == KERN_SUCCESS) {
			thread_set_thread_name(th, "hakios prof");
			thread_deallocate(th);
		}
	}
}

/* the counts since the last call (keys/counts up to max, the rest dropped), and stats[8]; the table starts over */
uint32_t hakios_prof_take(uint64_t *keys, uint32_t *counts, uint32_t max, uint32_t *stats);
uint32_t
hakios_prof_take(uint64_t *keys, uint32_t *counts, uint32_t max, uint32_t *stats)
{
	uint32_t n = 0;

	hprof_paused = 1;
	delay_for_interval(3, NSEC_PER_MSEC);           /* (samples in flight land) */
	for (uint32_t i = 0; i < HPROF_SLOTS; i++) {
		if (hprof_tab[i].key != 0 && hprof_tab[i].n != 0 && n < max) {
			keys[n] = hprof_tab[i].key;
			counts[n] = hprof_tab[i].n;
			n++;
		}
		hprof_tab[i].key = 0;
		hprof_tab[i].n = 0;
	}
	for (unsigned i = 0; i < 8; i++) {
		stats[i] = hprof_stat[i];
		hprof_stat[i] = 0;
	}
	hprof_paused = 0;
	return n;
}

/* the task's shared cache: where it is and its slide (false: none) */
bool hakios_prof_cache(task_t task, uint64_t *base, uint64_t *size, uint64_t *slide);
bool
hakios_prof_cache(task_t task, uint64_t *base, uint64_t *size, uint64_t *slide)
{
	vm_shared_region_t sr = vm_shared_region_get(task);

	if (sr == NULL) {
		return false;
	}
	*base = sr->sr_base_address;
	*size = sr->sr_size;
	*slide = sr->sr_slide;
	vm_shared_region_deallocate(sr);
	return true;
}
