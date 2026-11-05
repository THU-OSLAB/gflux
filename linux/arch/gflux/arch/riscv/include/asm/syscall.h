/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_FLUX_RISCV_SYSCALL_H
#define _ASM_FLUX_RISCV_SYSCALL_H

#include <uapi/linux/audit.h>
#include <asm/ptrace.h>
#include <asm/unistd.h>
asmlinkage long sys_riscv_flush_icache(unsigned long start, unsigned long end,
				       unsigned long flags);
asmlinkage long sys_flux_mmap(unsigned long addr, unsigned long len,
			      unsigned long prot, unsigned long flags,
			      unsigned long fd, unsigned long offset);

struct task_struct;
static inline int syscall_get_arch(struct task_struct *t)
{
	return AUDIT_ARCH_RISCV64;
}

static inline int syscall_get_nr(struct task_struct *t, struct pt_regs *r)
{
	return r->a7;
}

static inline void syscall_rollback(struct task_struct *t, struct pt_regs *r)
{
	r->a0 = r->orig_a0;
}

static inline long syscall_get_error(struct task_struct *t, struct pt_regs *r)
{
	return IS_ERR_VALUE(r->a0) ? r->a0 : 0;
}

static inline long syscall_get_return_value(struct task_struct *t,
					    struct pt_regs *r)
{
	return r->a0;
}

static inline void syscall_set_return_value(struct task_struct *t,
					    struct pt_regs *r, int e, long v)
{
	r->a0 = e ? e : v;
}

static inline void syscall_get_arguments(struct task_struct *t,
					 struct pt_regs *r, unsigned long *a)
{
	a[0] = r->orig_a0;
	memcpy(a + 1, &r->a1, 5 * sizeof(long));
}
#endif
