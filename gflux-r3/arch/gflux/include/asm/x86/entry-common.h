/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _ASM_X86_ENTRY_COMMON_H
#define _ASM_X86_ENTRY_COMMON_H

#include <asm/x86/fpu.h>
#include <asm/host_ops.h>
#include <asm/x86/processor.h>
#include <asm/ptrace.h>

/*
 * The inherited CALL-based syscall fast path preserves IRQ-enable state.
 * Direct guest entries instead mask software IRQs in r0; their task-owned
 * frames opt into the generic exit loop's enable/disable protocol. Hardware
 * IF stays enabled at CPL3 independently of this software state.
 */
static inline void local_irq_enable_exit_to_user(unsigned long ti_work)
{
	(void)ti_work;
#ifdef CONFIG_GFLUX_EXECUTABLE
	/* Direct r0 entries disabled software IRQs; their task-owned frames can
	 * enable delivery during exit work, including a sleeping signal handler.
	 * CALL-based syscall frames retain their original preserve-UIF protocol.
	 */
	if (current->thread.regs->flags & GFLUX_REGS_R0_ENTRY)
		local_irq_enable();
#endif
}
#define local_irq_enable_exit_to_user local_irq_enable_exit_to_user

static inline void local_irq_disable_exit_to_user(void)
{
#ifdef CONFIG_GFLUX_EXECUTABLE
	if (current->thread.regs->flags & GFLUX_REGS_R0_ENTRY)
		local_irq_disable();
#endif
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

#endif
