// SPDX-License-Identifier: GPL-2.0
#include <linux/completion.h>
#include <linux/delay.h>
#include <linux/init.h>
#include <linux/kthread.h>
#include <linux/stacktrace.h>
#include <linux/sched/debug.h>
#include <linux/sched/task.h>

static DECLARE_COMPLETION(trace_parked);
static DECLARE_COMPLETION(trace_release);
static DECLARE_COMPLETION(trace_finished);

static noinline int trace_sleeper(void *unused)
{
	complete(&trace_parked);
	wait_for_completion(&trace_release);
	complete(&trace_finished);
	return 0;
}

static int __init stacktrace_selftest(void)
{
	unsigned long entries[16], clipped[2];
	struct task_struct *task;
	unsigned int count = 0, round, i;

	if (!IS_ENABLED(CONFIG_FRAME_POINTER))
		return 0;
	BUG_ON(!stack_trace_save(entries, ARRAY_SIZE(entries), 0));
	task = kthread_create(trace_sleeper, NULL, "gflux-trace-test");
	BUG_ON(IS_ERR(task));
	get_task_struct(task);
	wake_up_process(task);
	wait_for_completion(&trace_parked);
	/* The completion can wake us before the other CPU finishes switching
	 * out. The arch walker deliberately declines running-task snapshots.
	 */
	for (round = 0; round < 100 && !count; round++) {
		count = stack_trace_save_tsk(task, entries, ARRAY_SIZE(entries), 0);
		if (!count)
			msleep(1);
	}
	BUG_ON(!count || count > ARRAY_SIZE(entries));
	for (i = 0; i < count; i++)
		BUG_ON(!__kernel_text_address(entries[i]));
	BUG_ON(stack_trace_save_tsk(task, clipped, ARRAY_SIZE(clipped), 0) != ARRAY_SIZE(clipped));
	complete(&trace_release);
	wait_for_completion(&trace_finished);
	put_task_struct(task);
	pr_info("gflux stack trace passed: current=1 sleeping=1 bounded=1\n");
	return 0;
}
late_initcall(stacktrace_selftest);
