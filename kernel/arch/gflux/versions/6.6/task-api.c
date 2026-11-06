// SPDX-License-Identifier: GPL-2.0
#include <linux/mm.h>
#include <linux/binfmts.h>
#include <linux/sched.h>
#include <linux/sched/mm.h>
#include <linux/sched/coredump.h>
#include <asm/gflux-task-api.h>

#ifdef CONFIG_GFLUX_HOST
void gflux_init_dumpable(struct mm_struct *mm)
{
	set_dumpable(mm, SUID_DUMP_USER);
}

void gflux_init_mm_cid(struct task_struct *task)
{
#ifdef CONFIG_SCHED_MM_CID
	task->mm_cid = -1;
	task->last_mm_cid = -1;
	task->mm_cid_active = 0;
	task->migrate_from_cpu = -1;
#endif
	sched_mm_cid_fork(task);
}
#endif
