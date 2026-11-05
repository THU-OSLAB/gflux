/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_GFLUX_ENTRY_H
#define _ASM_GFLUX_ENTRY_H
#include <linux/percpu.h>
#include <linux/sched/task_stack.h>

#include <asm/syscall.h>

#include <uapi/gflux/ops.h>
#include <uapi/gflux/mpk.h>

extern char __gflux_syscall_fast_end[], __gflux_syscall_rewrite_fast_end[];
extern void gflux_syscall_rewrite_fast(void);

/* CPU-local nesting evidence. A scheduling/migration check independently
 * rejects reuse across CPUs; do not expand every task_struct for this token.
 */
DECLARE_PER_CPU(unsigned long, gflux_async_sequence);

/* IRQs and exceptions must agree on the audited application transition PCs. */
static __always_inline bool gflux_entry_from_user(const struct pt_regs *regs,
				unsigned int pkru, bool in_kernel)
{
	bool transition;

#ifdef CONFIG_GFLUX_MPK
	/* All audited kernel transition PCs lie above the application arena.
	 * PKRU remains the authority: neither App-selected RSP nor in_kernel
	 * can turn an application context into a kernel continuation.
	 */
	BUG_ON(pkru != GFLUX_MPK_KERNEL_PKRU && pkru != GFLUX_MPK_APP_PKRU);
	if (pkru == GFLUX_MPK_KERNEL_PKRU)
		return false;
	if (likely(regs->ip < TASK_SIZE))
		return true;
#endif
	transition = gflux_syscall_on_user_return_path(regs->ip) ||
		(regs->ip >= (unsigned long)gflux_syscall_fast &&
		 regs->ip < (unsigned long)__gflux_syscall_fast_end) ||
		(regs->ip >= (unsigned long)gflux_syscall_rewrite_fast &&
		 regs->ip < (unsigned long)__gflux_syscall_rewrite_fast_end);
#ifdef CONFIG_GFLUX_MPK
	/* An application-selected RSP is not evidence of domain ownership. */
	return !transition && pkru == GFLUX_MPK_APP_PKRU;
#else
	bool on_stack = regs->sp >= (unsigned long)task_stack_page(current) &&
		regs->sp < task_stack_top(current);
	return !transition && !on_stack && !in_kernel;
#endif
}
#endif
