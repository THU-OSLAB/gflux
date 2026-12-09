/* SPDX-License-Identifier: GPL-2.0 */
/* Guest task switches save guest-owned FPU state. */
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

static __always_inline void switch_fpu_prepare(struct task_struct *prev)
{
	/* Faults can retain live SIMD through integer-only MM work. A signal,
	 * fork or kernel-FPU user may already have materialized it on demand.
	 */
	if (test_tsk_thread_flag(prev, TIF_USER) &&
	    !test_tsk_thread_flag(prev, TIF_NEED_FPU_LOAD)) {
		gflux_save_task_xstate(prev);
		gflux_set_need_fpu_load(task_thread_info(prev));
	}
}

#endif /* _ASM_GFLUX_FPU_SCHED_H */
