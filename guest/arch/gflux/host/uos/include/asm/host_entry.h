/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _ASM_GFLUX_HOST_ENTRY_H
#define _ASM_GFLUX_HOST_ENTRY_H

#include <linux/resume_user_mode.h>

#include <asm/fpu/sched.h>
#include <asm/ptrace.h>

#define ARCH_EXIT_TO_USER_MODE_WORK _TIF_GFLUX_RSEQ

static __always_inline void gflux_restore_user_fpstate(unsigned long ti_work)
{
	if (unlikely(ti_work & (1 << TIF_NEED_FPU_LOAD))) {
		current->thread.call_fp_control_saved = false;
		if (unlikely(restore_xstate(task_xstate(current)))) {
			memcpy(task_xstate(current), &init_task_xstate, PAGE_SIZE);
			WARN_ON_ONCE(restore_xstate(task_xstate(current)));
		}
		gflux_clear_need_fpu_load(current_thread_info());
	}
}

static inline void arch_exit_to_user_mode_prepare(struct pt_regs *regs,
						  unsigned long ti_work)
{
	gflux_restore_user_fpstate(ti_work);
}
#define arch_exit_to_user_mode_prepare arch_exit_to_user_mode_prepare

static inline void arch_exit_to_user_mode(void)
{
	current->thread.call_fpu_discardable = false;
	this_cpu_write(tls_pcpu.in_kernel, false);
}
#define arch_exit_to_user_mode arch_exit_to_user_mode

static inline void arch_enter_from_user_mode(struct pt_regs *regs)
{
	this_cpu_write(tls_pcpu.in_kernel, true);
}
#define arch_enter_from_user_mode arch_enter_from_user_mode

#endif /* _ASM_GFLUX_HOST_ENTRY_H */
