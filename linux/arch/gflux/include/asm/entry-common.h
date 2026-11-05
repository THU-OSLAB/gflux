/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _ASM_X86_ENTRY_COMMON_H
#define _ASM_X86_ENTRY_COMMON_H

#include <linux/resume_user_mode.h>

#include <asm/fpu.h>
#include <asm/fpu/sched.h>
#include <asm/processor.h>
#include <asm/ptrace.h>
#include <asm/rseq.h>

#define ARCH_EXIT_TO_USER_MODE_WORK _TIF_GFLUX_RSEQ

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

/*
 * The inherited CALL-based syscall fast path preserves IRQ-enable state.
 * Direct guest entries instead mask software IRQs in r0; their task-owned
 * frames opt into the generic exit loop's enable/disable protocol. Hardware
 * IF stays enabled at CPL3 independently of this software state.
 */
static inline void local_irq_enable_exit_to_user(unsigned long ti_work)
{
	(void)ti_work;
	/* Direct r0 entries disabled software IRQs; their task-owned frames can
	 * enable delivery during exit work, including a sleeping signal handler.
	 * CALL-based syscall frames retain their original preserve-UIF protocol.
	 */
	if (current->thread.regs->flags & GFLUX_REGS_R0_ENTRY)
		local_irq_enable();
}
#define local_irq_enable_exit_to_user local_irq_enable_exit_to_user

static inline void local_irq_disable_exit_to_user(void)
{
	if (current->thread.regs->flags & GFLUX_REGS_R0_ENTRY)
		local_irq_disable();
}
#define local_irq_disable_exit_to_user local_irq_disable_exit_to_user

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
	/* Restore the current application's task-owned TLS. */
	wrfsbase(current->thread.fsbase);
}
#define arch_exit_to_user_mode_prepare arch_exit_to_user_mode_prepare

static inline void arch_exit_to_user_mode(void)
{
	current->thread.call_fpu_discardable = false;
	this_cpu_write(tls_pcpu.in_kernel, false);
}
#define arch_exit_to_user_mode arch_exit_to_user_mode

static inline void arch_exit_to_user_mode_work(struct pt_regs *regs, unsigned long ti_work)
{
	/* Work can consume its TIF bit and modify regs before the final check. */
	regs->flags |= GFLUX_REGS_EXIT_WORK;
}
#define arch_exit_to_user_mode_work arch_exit_to_user_mode_work

static inline void arch_enter_from_user_mode(struct pt_regs *regs)
{
#ifdef CONFIG_GFLUX_MPK
	/* A verified new user entry starts the next recovery budget. Return
	 * preparation still executes in the kernel and must never rearm it.
	 */
	current->thread.kernel_pkey_retry = false;
#endif
	this_cpu_write(tls_pcpu.in_kernel, true);
}
#define arch_enter_from_user_mode arch_enter_from_user_mode

#endif
