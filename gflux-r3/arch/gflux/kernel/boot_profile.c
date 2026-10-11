// SPDX-License-Identifier: GPL-2.0
/* Opt-in buffered boot timings. Read after init; no per-initcall printk. */
#include <linux/atomic.h>
#include <linux/init.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/sched.h>
#include <trace/events/workqueue.h>
#include <asm/boot_profile.h>
#include <asm/platform.h>

#define MAX_PHASES 64
#define MAX_CALLS 2048
#define MAX_SWITCHES 512
#define MAX_WORK_EVENTS 256
struct boot_phase {
	const char *name;
	u64 tsc;
};

struct boot_call {
	unsigned long fn;
	u64 start, end;
	int ret;
};

struct boot_switch {
	u64 tsc;
	unsigned int prev, next, state;
	char prev_name[TASK_COMM_LEN], next_name[TASK_COMM_LEN];
};

struct boot_work {
	u64 tsc;
	work_func_t fn;
	unsigned int pid;
	bool start;
};

static struct {
	struct boot_phase phases[MAX_PHASES];
	struct boot_call calls[MAX_CALLS];
	struct boot_switch switches[MAX_SWITCHES];
	struct boot_work work_events[MAX_WORK_EVENTS];
	atomic_t nr_phases, nr_calls, nr_switches, nr_work_events;
	atomic64_t console_cycles, console_bytes, console_calls;
	u64 exec_end;
} profile = {
	.nr_phases = ATOMIC_INIT(0),
	.nr_calls = ATOMIC_INIT(0),
	.nr_switches = ATOMIC_INIT(0),
	.nr_work_events = ATOMIC_INIT(0),
	.console_cycles = ATOMIC64_INIT(0),
	.console_bytes = ATOMIC64_INIT(0),
	.console_calls = ATOMIC64_INIT(0),
};

u64 gflux_boot_cycles(void)
{
	u32 lo, hi;
	asm volatile("lfence; rdtsc; lfence" : "=a"(lo), "=d"(hi) : : "memory");
	return ((u64)hi << 32) | lo;
}

void gflux_boot_mark(const char *name)
{
	int index = atomic_fetch_inc(&profile.nr_phases);

	if (index < MAX_PHASES)
		profile.phases[index] = (struct boot_phase) { name, gflux_boot_cycles() };
}

void gflux_boot_initcall(unsigned long fn, u64 start, u64 end, int ret)
{
	int index;
	if (READ_ONCE(profile.exec_end))
		return;
	index = atomic_fetch_inc(&profile.nr_calls);
	if (index < MAX_CALLS)
		profile.calls[index] = (struct boot_call) { fn, start, end, ret };
}

void gflux_boot_console(u64 start, unsigned int bytes)
{
	if (READ_ONCE(profile.exec_end))
		return;
	atomic64_add(gflux_boot_cycles() - start, &profile.console_cycles);
	atomic64_add(bytes, &profile.console_bytes);
	atomic64_inc(&profile.console_calls);
}

void gflux_boot_exec_complete(void)
{
	gflux_boot_mark("exec.end");
	smp_store_release(&profile.exec_end, gflux_boot_cycles());
}

void gflux_boot_switch(struct task_struct *prev, struct task_struct *next)
{
	int index;

	if (READ_ONCE(profile.exec_end))
		return;
	index = atomic_fetch_inc(&profile.nr_switches);
	if (index < MAX_SWITCHES) {
		profile.switches[index] = (struct boot_switch) {
			.tsc = gflux_boot_cycles(), .prev = prev->pid,
			.next = next->pid, .state = READ_ONCE(prev->__state),
		};
		strscpy(profile.switches[index].prev_name, prev->comm, TASK_COMM_LEN);
		strscpy(profile.switches[index].next_name, next->comm, TASK_COMM_LEN);
	}
}

static void boot_work_record(work_func_t fn, bool start)
{
	int index;

	if (READ_ONCE(profile.exec_end))
		return;
	index = atomic_fetch_inc(&profile.nr_work_events);
	if (index < MAX_WORK_EVENTS)
		profile.work_events[index] = (struct boot_work) {
			.tsc = gflux_boot_cycles(), .fn = fn,
			.pid = current->pid, .start = start,
		};
}

static void boot_work_start(void *unused, struct work_struct *work)
{
	boot_work_record(work->func, true);
}

static void boot_work_end(void *unused, struct work_struct *work, work_func_t fn)
{
	boot_work_record(fn, false);
}

static int __init boot_work_init(void)
{
	int ret = register_trace_workqueue_execute_start(boot_work_start, NULL);

	if (ret)
		return ret;
	ret = register_trace_workqueue_execute_end(boot_work_end, NULL);
	if (ret)
		unregister_trace_workqueue_execute_start(boot_work_start, NULL);
	return ret;
}
early_initcall(boot_work_init);

static int boot_profile_show(struct seq_file *m, void *unused)
{
	int i, np = min(atomic_read(&profile.nr_phases), MAX_PHASES);
	int nc = min(atomic_read(&profile.nr_calls), MAX_CALLS);
	u64 end = smp_load_acquire(&profile.exec_end);
	/* Boot callbacks have finished before publishing exec_end. */
	if (!end)
		return -EAGAIN;
	seq_printf(m, "SUMMARY instance=%lu tsc_hz=%llu exec_end=%llu console_cycles=%lld console_bytes=%lld console_calls=%lld phases=%d calls=%d dropped=%d\n",
		gflux_instance_id, gflux_tsc_hz, end,
		atomic64_read(&profile.console_cycles), atomic64_read(&profile.console_bytes),
		atomic64_read(&profile.console_calls), np, nc,
		max(atomic_read(&profile.nr_phases) - MAX_PHASES, 0) +
		max(atomic_read(&profile.nr_calls) - MAX_CALLS, 0));
	for (i = 0; i < np; i++)
		seq_printf(m, "PHASE name=%s tsc=%llu\n", profile.phases[i].name, profile.phases[i].tsc);
	for (i = 0; i < nc; i++)
		seq_printf(m, "CALL name=%ps start=%llu end=%llu ret=%d\n",
			(void *)profile.calls[i].fn, profile.calls[i].start, profile.calls[i].end, profile.calls[i].ret);
	for (i = 0; i < min(atomic_read(&profile.nr_switches), MAX_SWITCHES); i++)
		seq_printf(m, "SWITCH prev=%u next=%u state=%u tsc=%llu prev_name=%s next_name=%s\n",
			profile.switches[i].prev, profile.switches[i].next, profile.switches[i].state, profile.switches[i].tsc,
			profile.switches[i].prev_name, profile.switches[i].next_name);
	for (i = 0; i < min(atomic_read(&profile.nr_work_events), MAX_WORK_EVENTS); i++)
		seq_printf(m, "WORK pid=%u name=%ps start=%u tsc=%llu\n",
			profile.work_events[i].pid, profile.work_events[i].fn,
			profile.work_events[i].start, profile.work_events[i].tsc);
	return 0;
}

static int __init boot_profile_init(void)
{
	return proc_create_single("gflux_boot_profile", 0400, NULL,
				  boot_profile_show) ? 0 : -ENOMEM;
}
fs_initcall(boot_profile_init);
