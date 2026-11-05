/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_GFLUX_RSEQ_H
#define _ASM_GFLUX_RSEQ_H
#include <linux/types.h>

struct task_struct;
struct pt_regs;

/* Included after task/thread flag accessors in linux/sched.h. Running-task
 * rseq events are private to that task. Fork/migration notifications for a
 * different task retain the generic atomic flag, as do remote task-work
 * writers. No remote writer may set TIF_GFLUX_RSEQ.
 */
static __always_inline void gflux_rseq_set_notify(struct task_struct *task)
{
	struct thread_info *ti;

	if (unlikely(task != current)) {
		set_tsk_thread_flag(task, TIF_NOTIFY_RESUME);
		return;
	}
	ti = task_thread_info(task);
	asm volatile("orb %1, %0"
		: "+m"(((u8 *)&ti->flags)[TIF_GFLUX_RSEQ / 8])
		: "i"(1 << (TIF_GFLUX_RSEQ % 8)) : "memory", "cc");
}

static __always_inline void gflux_rseq_clear_notify(struct thread_info *ti)
{
	asm volatile("andb %1, %0"
		: "+m"(((u8 *)&ti->flags)[TIF_GFLUX_RSEQ / 8])
		: "i"(~(1 << (TIF_GFLUX_RSEQ % 8))) : "memory", "cc");
}

bool gflux_rseq_inactive_notify(struct task_struct *task, struct pt_regs *regs);

#endif
