/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_GFLUX_HOST_PTRACE_H
#define _ASM_GFLUX_HOST_PTRACE_H

#include <linux/errno.h>

#ifndef __ASSEMBLY__
static __always_inline bool regs_irqs_disabled(struct pt_regs *regs)
{
	/* Delivered guest events always capture an enabled IRQ mask. */
	(void)regs;
	return false;
}

struct task_struct;
int ptrace_request(struct task_struct *child, long request,
		   unsigned long addr, unsigned long data);

static inline long arch_ptrace(struct task_struct *child, long request,
			       unsigned long addr, unsigned long data)
{
	return ptrace_request(child, request, addr, data);
}

static inline void ptrace_disable(struct task_struct *child)
{
}
#endif

#endif /* _ASM_GFLUX_HOST_PTRACE_H */
