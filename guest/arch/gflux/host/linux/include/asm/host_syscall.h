/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _ASM_GFLUX_HOST_SYSCALL_H
#define _ASM_GFLUX_HOST_SYSCALL_H

#include <asm/host_ops.h>

static inline void syscall_set_arguments(struct task_struct *task,
					struct pt_regs *regs,
					const unsigned long *args)
{
	regs->di = args[0];
	regs->si = args[1];
	regs->dx = args[2];
	regs->r10 = args[3];
	regs->r8 = args[4];
	regs->r9 = args[5];
}

static inline void syscall_get_arguments(struct task_struct *task,
					 struct pt_regs *regs,
					 unsigned long *args)
{
	{
		*args++ = regs->di;
		*args++ = regs->si;
		*args++ = regs->dx;
		*args++ = regs->r10;
		*args++ = regs->r8;
		*args = regs->r9;
	}
}

__noreturn void syscall_ret_to_user(struct pt_regs *regs);
struct gflux_thread_state;
__noreturn void gflux_run_user(struct gflux_thread_state *state);
void gflux_kernel_entry(void);

void syscall_ret_to_env(struct pt_regs *regs);

#endif /* _ASM_GFLUX_HOST_SYSCALL_H */
