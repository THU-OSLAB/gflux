/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _ASM_GFLUX_HOST_SYSCALL_H
#define _ASM_GFLUX_HOST_SYSCALL_H

static inline void syscall_set_arguments(struct task_struct *task,
					struct pt_regs *regs,
					const unsigned long *args)
{
	if (regs->flags & GFLUX_REGS_SYSCALL_C_ABI) {
		regs->si = args[0];
		regs->dx = args[1];
		regs->cx = args[2];
		regs->r8 = args[3];
		regs->r9 = args[4];
		regs->r10 = args[5];
		return;
	}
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
	if (regs->flags & GFLUX_REGS_SYSCALL_C_ABI) {
		/* The C ABI entry saves the sixth argument in r10. */
		*args++ = regs->si;
		*args++ = regs->dx;
		*args++ = regs->cx;
		*args++ = regs->r8;
		*args++ = regs->r9;
		*args = regs->r10;
	} else {
		*args++ = regs->di;
		*args++ = regs->si;
		*args++ = regs->dx;
		*args++ = regs->r10;
		*args++ = regs->r8;
		*args = regs->r9;
	}
}

void syscall_ret_to_user(struct pt_regs *regs);
extern char __gflux_syscall_ret_to_user_end[];

static __always_inline bool
gflux_syscall_on_user_return_path(unsigned long ip)
{
	return ip >= (unsigned long)syscall_ret_to_user &&
	       ip < (unsigned long)__gflux_syscall_ret_to_user_end;
}

#endif /* _ASM_GFLUX_HOST_SYSCALL_H */
