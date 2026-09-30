/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_GFLUX_XOL_H
#define _ASM_GFLUX_XOL_H

#include <linux/mm.h>
#include <linux/signal.h>

struct pt_regs;
struct task_struct;
struct gflux_exception;
struct gflux_xol_state;
void __noreturn gflux_direct_syscall(struct pt_regs *regs);

static inline bool gflux_xol_required(unsigned long flags)
{
	return IS_ENABLED(CONFIG_GFLUX_MPK) && (flags & VM_EXEC) &&
	       (flags & (VM_MAYSHARE | VM_WRITE));
}

#ifdef CONFIG_GFLUX_MPK
bool gflux_xol_pending(void);
bool gflux_xol_exception(int *sig, siginfo_t *si, struct pt_regs *regs,
			 struct gflux_exception *exception);
void gflux_xol_finish_fault(struct pt_regs *regs,
			   unsigned long error, unsigned long fault_address);
void gflux_xol_interrupt(struct pt_regs *regs);
void gflux_xol_release(struct task_struct *task);
#else
static inline bool gflux_xol_pending(void) { return false; }
static inline void gflux_xol_release(struct task_struct *task) { }
#endif

#endif
