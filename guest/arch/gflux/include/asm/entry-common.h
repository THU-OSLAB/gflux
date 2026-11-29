/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _ASM_X86_ENTRY_COMMON_H
#define _ASM_X86_ENTRY_COMMON_H

#ifndef CONFIG_GFLUX_HOST_LINUX
#include <linux/resume_user_mode.h>
#endif

#include <asm/fpu.h>
#ifdef CONFIG_GFLUX_HOST_LINUX
#include <asm/host_ops.h>
#else
#include <asm/fpu/sched.h>
#endif
#include <asm/processor.h>
#ifndef CONFIG_GFLUX_HOST_LINUX
#include <asm/ptrace.h>
#endif

#ifdef CONFIG_GFLUX_HOST_LINUX
/*
 * gflux syscall entry is a normal CALL and does not change IRQ mask.  Likewise, its
 * return is a JMP rather than UIRET, so the generic exit loop must preserve the
 * interrupted hardware state instead of applying the upstream x86 IRQ
 * enable/disable protocol.  Real IRQ entry and local_irq_* retain their
 * hardware TESTUI/STUI/CLUI semantics.
 */
static inline void local_irq_enable_exit_to_user(unsigned long ti_work)
{
	(void)ti_work;
}
#define local_irq_enable_exit_to_user local_irq_enable_exit_to_user

static inline void local_irq_disable_exit_to_user(void)
{
}
#define local_irq_disable_exit_to_user local_irq_disable_exit_to_user

static __always_inline void gflux_restore_user_fpstate(unsigned long ti_work)
{
	if (unlikely(ti_work & (1 << TIF_NEED_FPU_LOAD))) {
		if (unlikely(restore_xstate(task_xstate(current)))) {
			memcpy(task_xstate(current), &init_task_xstate, PAGE_SIZE);
			WARN_ON_ONCE(restore_xstate(task_xstate(current)));
		}
		clear_thread_flag(TIF_NEED_FPU_LOAD);
	}
}

static inline void arch_exit_to_user_mode_prepare(struct pt_regs *regs,
						  unsigned long ti_work)
{
	gflux_restore_user_fpstate(ti_work);
	/* Only application returns use this hook; Env restores its captured TLS. */
	wrfsbase(current->thread.fsbase);
}
#define arch_exit_to_user_mode_prepare arch_exit_to_user_mode_prepare

DECLARE_PER_CPU(bool, gflux_host_tsc_disabled);

static inline void arch_exit_to_user_mode(void)
{
	if (unlikely(test_thread_flag(TIF_NOTSC)))
		gflux_tsc_restore_user_mode(true);
	this_cpu_write(tls_pcpu.in_kernel, false);
}
#define arch_exit_to_user_mode arch_exit_to_user_mode

static inline void arch_enter_from_user_mode(struct pt_regs *regs)
{
	this_cpu_write(tls_pcpu.in_kernel, true);
	if (unlikely(this_cpu_read(gflux_host_tsc_disabled)))
		gflux_tsc_enter_kernel_mode();
}
#define arch_enter_from_user_mode arch_enter_from_user_mode
#else
#define ARCH_EXIT_TO_USER_MODE_WORK _TIF_GFLUX_RSEQ


/*
 * The inherited CALL-based syscall fast path preserves IRQ-enable state.
 * Direct guest entries instead mask software IRQs in host; their task-owned
 * frames opt into the generic exit loop's enable/disable protocol. Hardware
 * IF stays enabled at CPL3 independently of this software state.
 */
static inline void local_irq_enable_exit_to_user(unsigned long ti_work)
{
	(void)ti_work;
	/* Direct host entries disabled software IRQs; their task-owned frames can
	 * enable delivery during exit work, including a sleeping signal handler.
	 * CALL-based syscall frames retain their original IRQ-mask protocol.
	 */
	if (current->thread.regs->flags & GFLUX_REGS_HOST_ENTRY)
		local_irq_enable();
}
#define local_irq_enable_exit_to_user local_irq_enable_exit_to_user

static inline void local_irq_disable_exit_to_user(void)
{
	if (current->thread.regs->flags & GFLUX_REGS_HOST_ENTRY)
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
	this_cpu_write(tls_pcpu.in_kernel, true);
}
#define arch_enter_from_user_mode arch_enter_from_user_mode
#endif
#include <linux/sched/task_stack.h>

static __always_inline bool on_thread_stack(void)
{
	unsigned long stack_pointer = (unsigned long)&stack_pointer;
	unsigned long base = (unsigned long)task_stack_page(current);

	return stack_pointer - base < THREAD_SIZE;
}

#endif
