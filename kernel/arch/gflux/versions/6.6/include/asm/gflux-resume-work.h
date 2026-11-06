/* SPDX-License-Identifier: GPL-2.0 */
#include <asm/rseq.h>

static __always_inline void gflux_resume_user_mode_work(struct pt_regs *regs,
						      unsigned long ti_work)
{
	/* Clear only our task-owned event before processing it. A preemption
	 * during any callback can then requeue rseq work for the next loop.
	 * Generic notifications retain their atomic clear and publication
	 * barrier. With only rseq pending, leave any arriving generic flag set.
	 * Both routes execute the same complete resume-work body.
	 */
	gflux_rseq_clear_notify(current_thread_info());
	if (ti_work & _TIF_NOTIFY_RESUME)
		resume_user_mode_work(regs);
	else
		resume_user_mode_work_body(regs);
}
