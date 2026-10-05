// SPDX-License-Identifier: GPL-2.0
/* Exercise generic task-work publication alongside the private rseq flag. */
#include <linux/init.h>
#include <linux/sched/task_stack.h>
#include <linux/smp.h>
#include <linux/task_work.h>

#include <asm/entry-common.h>

struct rseq_work_probe {
	struct callback_head work;
	struct task_struct *target;
	unsigned long payload;
	unsigned int completed;
	bool requeue;
};

static void rseq_work_callback(struct callback_head *work)
{
	struct rseq_work_probe *probe = container_of(work, struct rseq_work_probe, work);

	BUG_ON(current != probe->target || probe->payload != 0x51c92a17UL);
	probe->completed++;
	if (probe->requeue)
		gflux_rseq_set_notify(current);
}

static void rseq_work_publish(void *argument)
{
	struct rseq_work_probe *probe = argument;

	probe->payload = 0x51c92a17UL;
	BUG_ON(task_work_add(probe->target, &probe->work, TWA_RESUME));
}

static int __init gflux_rseq_work_selftest(void)
{
	struct rseq_work_probe probe = { .target = current };
	unsigned long snapshot;
	int cpu = cpumask_any_but(cpu_online_mask, raw_smp_processor_id());

	/* Boot's init task has no rseq registration; only the flag and complete
	 * resume-work protocol are under test here. User-space tests separately
	 * verify rseq publication, preemption, migration and active sections.
	 */
	BUG_ON(current->rseq);
	resume_user_mode_work(NULL);
	init_task_work(&probe.work, rseq_work_callback);
	gflux_rseq_set_notify(current);
	snapshot = read_thread_flags();
	BUG_ON(!(snapshot & _TIF_GFLUX_RSEQ) || (snapshot & _TIF_NOTIFY_RESUME));
	if (cpu < nr_cpu_ids)
		BUG_ON(smp_call_function_single(cpu, rseq_work_publish, &probe, 1));
	else
		rseq_work_publish(&probe);
	/* The snapshot predates publication: the private route must not clear
	 * the generic flag. The callback's published payload must be visible.
	 */
	gflux_resume_user_mode_work(NULL, snapshot);
	BUG_ON(probe.completed != 1 || !(read_thread_flags() & _TIF_NOTIFY_RESUME));
	gflux_resume_user_mode_work(NULL, read_thread_flags());
	BUG_ON(read_thread_flags() & (_TIF_GFLUX_RSEQ | _TIF_NOTIFY_RESUME));

	probe.requeue = true;
	init_task_work(&probe.work, rseq_work_callback);
	gflux_rseq_set_notify(current);
	rseq_work_publish(&probe);
	gflux_resume_user_mode_work(NULL, read_thread_flags());
	BUG_ON(probe.completed != 2 || !(read_thread_flags() & _TIF_GFLUX_RSEQ));
	gflux_resume_user_mode_work(NULL, read_thread_flags());
	BUG_ON(read_thread_flags() & (_TIF_GFLUX_RSEQ | _TIF_NOTIFY_RESUME));
	pr_info("gflux rseq work: publication, generic flag retention and requeue passed\n");
	return 0;
}
late_initcall(gflux_rseq_work_selftest);
