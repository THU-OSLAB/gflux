/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_GFLUX_HOST_PTRACE_H
#define _ASM_GFLUX_HOST_PTRACE_H

#include <uapi/asm/ptrace.h>

/* Software-only state: hardware RFLAGS and signal frames use bits 0..31.
 * Bit 32 is reserved; bit 33 is the umode field below.
 * Bits 34..37 are internal flags, not sequential operation numbers.
 */
#define GFLUX_REGS_IRQ_DISABLED (1ULL << 34)
#define GFLUX_REGS_HOST_ENTRY (1ULL << 35)
#define GFLUX_REGS_SYSCALL_C_ABI_BIT 36
#define GFLUX_REGS_SYSCALL_C_ABI (1ULL << GFLUX_REGS_SYSCALL_C_ABI_BIT)
#define GFLUX_REGS_EXIT_WORK (1ULL << 37)

#ifndef __ASSEMBLY__
static __always_inline bool regs_irqs_disabled(struct pt_regs *regs)
{
	/* IRQ entry frames always arrived enabled; direct exceptions can arrive in
	 * either software IRQ state, independently of hardware RFLAGS.IF.
	 */
	return !!(regs->flags & GFLUX_REGS_IRQ_DISABLED);
}

#include <linux/errno.h>

struct task_struct;
int ptrace_request(struct task_struct *child, long request,
		   unsigned long addr, unsigned long data);

long arch_ptrace(struct task_struct *child, long request,
		 unsigned long addr, unsigned long data);

static inline void ptrace_disable(struct task_struct *child)
{
}

#endif /* !__ASSEMBLY__ */

#endif /* _ASM_GFLUX_HOST_PTRACE_H */
