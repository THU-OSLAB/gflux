/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_GFLUX_ENTRY_H
#define _ASM_GFLUX_ENTRY_H
#include <linux/percpu.h>
#include <linux/sched/task_stack.h>

#include <asm/syscall.h>

#include <uapi/gflux/ops.h>

extern char __gflux_syscall_fast_end[], __gflux_syscall_raw_end[];
extern void gflux_syscall_raw(void);

/* CPU-local nesting evidence. A scheduling/migration check independently
 * rejects reuse across CPUs; do not expand every task_struct for this token.
 */
DECLARE_PER_CPU(unsigned long, gflux_async_sequence);

/* IRQs and exceptions must agree on the audited application transition PCs. */
static __always_inline bool gflux_entry_from_user(const struct pt_regs *regs,
				bool in_kernel)
{
	bool transition;

	transition = gflux_syscall_on_user_return_path(regs->ip) ||
		(regs->ip >= (unsigned long)gflux_syscall_fast &&
		 regs->ip < (unsigned long)__gflux_syscall_fast_end) ||
		(regs->ip >= (unsigned long)gflux_syscall_raw &&
		 regs->ip < (unsigned long)__gflux_syscall_raw_end);
	bool on_stack = regs->sp >= (unsigned long)task_stack_page(current) &&
		regs->sp < task_stack_top(current);
	return !transition && !on_stack && !in_kernel;
}
#endif
