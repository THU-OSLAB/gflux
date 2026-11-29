/* SPDX-License-Identifier: GPL-2.0-only */
/* System calls use the guest register frame and the selected host entry path. */
/*
 * Access to user system call parameters and results
 *
 * Copyright (C) 2008-2009 Red Hat, Inc.  All rights reserved.
 *
 * See asm-generic/syscall.h for descriptions of what we must do here.
 */


#ifndef _ASM_GFLUX_SYSCALL_H
#define _ASM_GFLUX_SYSCALL_H

#include <linux/sched.h>
#include <linux/err.h>
#ifdef CONFIG_GFLUX_HOST_LINUX
#include <asm/host_ops.h>
#endif
#include <asm/thread_info.h> /* for TS_COMPAT */
#include <asm/unistd.h>
#include <asm/processor.h>

#include <uapi/linux/audit.h>

static inline int syscall_get_arch(struct task_struct *task)
{
	return AUDIT_ARCH_X86_64;
}

typedef long (*syscall_ptr_t)(long a1, ...);

extern const void *syscall_table[];

/*
 * Only the low 32 bits of orig_ax are meaningful, so we return int.
 * This importantly ignores the high bits on 64-bit, so comparisons
 * sign-extend the low 32 bits.
 */
static inline int syscall_get_nr(struct task_struct *task, struct pt_regs *regs)
{
	return regs->orig_ax;
}

static inline void syscall_rollback(struct task_struct *task,
				    struct pt_regs *regs)
{
	regs->ax = regs->orig_ax;
}

static inline void syscall_set_nr(struct task_struct *task,
				  struct pt_regs *regs, int nr)
{
	regs->orig_ax = nr;
}

#ifdef CONFIG_GFLUX_HOST_LINUX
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
#else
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
#endif
static inline long syscall_get_error(struct task_struct *task,
				     struct pt_regs *regs)
{
	unsigned long error = regs->ax;
	return IS_ERR_VALUE(error) ? error : 0;
}

static inline long syscall_get_return_value(struct task_struct *task,
					    struct pt_regs *regs)
{
	return regs->ax;
}

static inline void syscall_set_return_value(struct task_struct *task,
					    struct pt_regs *regs, int error,
					    long val)
{
	regs->ax = (long)error ?: val;
}

#ifdef CONFIG_GFLUX_HOST_LINUX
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

void syscall_ret_to_user(struct pt_regs *regs);
extern char __gflux_syscall_ret_to_user_end[];

static __always_inline bool
gflux_syscall_on_user_return_path(unsigned long ip)
{
	return ip >= (unsigned long)syscall_ret_to_user &&
	       ip < (unsigned long)__gflux_syscall_ret_to_user_end;
}

void syscall_ret_to_env(struct pt_regs *regs);

long gflux_fork(unsigned long clone_flags, unsigned long newsp,
	       void __user *parent_tidptr, void __user *child_tidptr,
	       unsigned long tls);
#else
static inline void syscall_get_arguments(struct task_struct *task,
					 struct pt_regs *regs,
					 unsigned long *args)
{
	if (regs->flags & GFLUX_REGS_SYSCALL_C_ABI) {
		/* The direct CALL gate captured stack arg6 in r10 before entry. */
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

long gflux_fork(unsigned long clone_flags, unsigned long newsp,
	       void __user *parent_tidptr, void __user *child_tidptr,
	       unsigned long tls);
#endif
/* gflux signal restorers are supplied by libc; its vDSO has no restorer. */
static inline bool arch_syscall_is_vdso_sigreturn(struct pt_regs *regs)
{
	return false;
}

#endif /* _ASM_GFLUX_SYSCALL_H */
