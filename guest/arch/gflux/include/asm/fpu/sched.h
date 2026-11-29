/* SPDX-License-Identifier: GPL-2.0 */
/* Guest task switches save guest-owned state under the selected host contract. */
#ifndef _ASM_GFLUX_FPU_SCHED_H
#define _ASM_GFLUX_FPU_SCHED_H

#include <linux/sched.h>

#include <asm/fpu.h>
#include <asm/processor.h>

static_assert(TIF_USER == 10 && TIF_NEED_FPU_LOAD == 11);

/* Byte 1 contains task-owned USER/FPU/rseq bits; ptrace FP writers require
 * the task stopped. Remote rseq notifications use TIF_NOTIFY_RESUME instead.
 * set_ti_thread_flag() uses a locked operation on SMP. __set_bit() instead
 * performs an unlocked word RMW, which can lose remote updates in other bytes.
 * These byte operations preserve those flags. Keep remote-written TIF bits
 * out of byte 1, and use the generic atomic setters for them.
 */
static __always_inline void gflux_set_need_fpu_load(struct thread_info *ti)
{
	asm volatile("orb %1, %0"
		: "+m"(((u8 *)&ti->flags)[TIF_NEED_FPU_LOAD / 8])
		: "i"(1 << (TIF_NEED_FPU_LOAD % 8)) : "memory", "cc");
}

static __always_inline void gflux_clear_need_fpu_load(struct thread_info *ti)
{
	asm volatile("andb %1, %0"
		: "+m"(((u8 *)&ti->flags)[TIF_NEED_FPU_LOAD / 8])
		: "i"(~(1 << (TIF_NEED_FPU_LOAD % 8))) : "memory", "cc");
}

static __always_inline bool switch_fpu_prepare(struct task_struct *prev,
					     struct task_struct *next)
{
	bool shared_call_fp = prev->mm && prev->mm == next->mm &&
		prev->thread.call_fpu_discardable &&
		!prev->ptrace && !next->ptrace &&
		!test_tsk_thread_flag(prev, TIF_NEED_FPU_LOAD) &&
		next->thread.call_fpu_discardable &&
		next->thread.call_fp_control_saved &&
		test_tsk_thread_flag(next, TIF_NEED_FPU_LOAD);

	/* Faults can retain live SIMD through integer-only MM work. A signal,
	 * fork or kernel-FPU user may already have materialized it on demand.
	 */
	if (test_tsk_thread_flag(prev, TIF_USER) &&
	    !test_tsk_thread_flag(prev, TIF_NEED_FPU_LOAD)) {
		if (prev->thread.call_fpu_discardable && !prev->ptrace)
			gflux_save_call_fp_control(prev);
		else
			gflux_save_task_xstate(prev);
		gflux_set_need_fpu_load(task_thread_info(prev));
	}
	return shared_call_fp;
}

static __always_inline void switch_fpu_finish(struct task_struct *prev,
					    struct task_struct *next,
					    bool shared_call_fp)
{
	struct xregs_state *fp, *old_fp;

	/* Suspended SysV calls may clobber vector data within one mm. Other
	 * switches retain the task-owned restore on return to the application.
	 */
	if (!shared_call_fp)
		return;
	fp = task_xstate(next);
	old_fp = task_xstate(prev);

	/* Status is caller-clobbered. Clear pending x87 exceptions before any
	 * incoming unmasked control word; equal masked controls need no restore.
	 */
	if ((fp->i387.cwd & 0x3f) != 0x3f)
		asm volatile("fnclex" : : : "memory");
	if (fp->i387.cwd != old_fp->i387.cwd)
		asm volatile("fldcw %0" : : "m"(fp->i387.cwd) : "memory");
	if ((fp->i387.mxcsr ^ old_fp->i387.mxcsr) & 0xffc0)
		asm volatile("ldmxcsr %0" : : "m"(fp->i387.mxcsr) : "memory");
	/* No XRSTOR canonicalized the software-edited image. Keep its marker
	 * so a later exact save materializes every component with full XSAVE.
	 */
	gflux_clear_need_fpu_load(task_thread_info(next));
}

#endif /* _ASM_GFLUX_FPU_SCHED_H */
