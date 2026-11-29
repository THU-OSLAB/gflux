// SPDX-License-Identifier: GPL-2.0
#include <linux/mm.h>
#include <linux/binfmts.h>
#include <linux/sched.h>
#include <linux/sched/mm.h>
#include <linux/sched/coredump.h>
#include <asm/gflux-task-api.h>

#ifdef CONFIG_GFLUX_HOST_LINUX
void gflux_init_dumpable(struct mm_struct *mm)
{
	BUG_ON(mm != current->mm);
	task_exec_state_set_dumpable(TASK_DUMPABLE_OWNER);
}

void gflux_init_mm_cid(struct task_struct *task)
{
	/* Native host-mm projections cannot use the scheduler MM-CID cache. */
	BUILD_BUG_ON(IS_ENABLED(CONFIG_SCHED_MM_CID));
}
#endif
