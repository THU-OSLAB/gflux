/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_GFLUX_CONTEXT_H
#define _ASM_GFLUX_CONTEXT_H
#include <uapi/asm/gflux_context.h>
struct pt_regs;
struct xregs_state;

void gflux_register_exceptions(void);
u64 gflux_fault_count(void);
void __noreturn gflux_exception_entry(struct gflux_context *context,
					  struct xregs_state *xstate);
void __noreturn gflux_syscall_return(struct pt_regs *regs);
void __noreturn gflux_resume_context(struct gflux_context *context,
					 unsigned long flags);
void __noreturn gflux_notify_return(struct pt_regs *regs
#ifdef CONFIG_GFLUX_MPK
					, unsigned int pkru
#endif
);
#endif
