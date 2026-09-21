/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_GFLUX_XOL_H
#define _ASM_GFLUX_XOL_H

#include <linux/mm.h>
#include <linux/signal.h>

struct pt_regs;
struct task_struct;
struct gflux_deferred_fault;
struct gflux_xol_state;

static inline bool gflux_xol_required(unsigned long flags)
{
	return IS_ENABLED(CONFIG_GFLUX_MPK) && (flags & VM_EXEC) &&
	       (flags & (VM_MAYSHARE | VM_WRITE));
}

#ifdef CONFIG_GFLUX_MPK
bool gflux_xol_signal(int *sig, siginfo_t *si, void *context);
void gflux_xol_finish_fault(struct pt_regs *regs,
			   const struct gflux_deferred_fault *fault);
void gflux_xol_interrupt(struct pt_regs *regs);
void gflux_xol_release(struct task_struct *task);
void __noreturn gflux_xol_syscall(struct pt_regs *regs);
#else
static inline void gflux_xol_release(struct task_struct *task) { }
#endif

#endif
