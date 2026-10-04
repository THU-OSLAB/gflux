/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_GFLUX_RETURN_H
#define _ASM_GFLUX_RETURN_H

/* Private per-mm mappings in the existing non-application address hole. */
#define GFLUX_RETURN_BASE 0x600000000000UL
#define GFLUX_RETURN_END  0x680000000000UL
#define GFLUX_RETURN_RFLAGS_MASK 0x00250fd7UL

#ifndef __ASSEMBLY__
#include <linux/types.h>

#include <asm/return_flags.h>

#include <uapi/gflux/return.h>

struct mm_struct;
struct task_struct;
struct gflux_context;
struct pt_regs;

void gflux_register_return(void);
void gflux_return_invalidate(void);
int gflux_return_alloc(struct task_struct *task);
void gflux_return_release(struct task_struct *task);
/* Sleepable new-mm admission only; never while holding a return_mutex. */
void gflux_return_reclaim(void);
void gflux_return_free_tables(struct mm_struct *mm);
unsigned long gflux_return_operands(const struct gflux_return_context *record,
				   unsigned long *variant);

void __noreturn gflux_return_regs(const struct pt_regs *regs,
		unsigned long fsbase, unsigned int pkru, bool enable_irqs);
void __noreturn gflux_syscall_return(struct pt_regs *regs);
void __noreturn gflux_notify_return(struct pt_regs *regs
#ifdef CONFIG_GFLUX_MPK
				 , unsigned int pkru
#endif
);
void __noreturn gflux_return_local(unsigned long frame, unsigned int pkru,
	unsigned long fsbase, void *notify, unsigned long variant);
extern const char __gflux_return_committed[], __gflux_return_end[];
#endif
#endif
