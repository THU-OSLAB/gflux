/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_GFLUX_LOCAL_RETURN_H
#define _ASM_GFLUX_LOCAL_RETURN_H

/* Private per-mm mappings in the existing non-application address hole. */
#define GFLUX_RETURN_BASE 0x600000000000UL
#define GFLUX_RETURN_END  0x680000000000UL
#define GFLUX_RETURN_RFLAGS_MASK 0x00250fd7UL

#ifndef __ASSEMBLY__
#include <linux/types.h>
struct mm_struct;
struct task_struct;
struct gflux_context;
struct pt_regs;

/* Exactly the pop order in gflux_iret_local followed by the IA-32e frame. */
struct gflux_return_frame {
	u64 gprs[15];
	u64 ip, cs, flags, sp, ss;
};

int gflux_return_alloc(struct task_struct *task);
void gflux_return_release(struct task_struct *task);
/* Sleepable new-mm admission only; never while holding a return_mutex. */
void gflux_return_reclaim(void);
void gflux_return_free_tables(struct mm_struct *mm);
void __noreturn gflux_return_regs(const struct pt_regs *regs,
		unsigned long fsbase, unsigned int pkru, bool enable_irqs);
void __noreturn gflux_syscall_return(struct pt_regs *regs);
void __noreturn gflux_notify_return(struct pt_regs *regs
#ifdef CONFIG_GFLUX_MPK
				 , unsigned int pkru
#endif
);
bool gflux_local_return_source(unsigned long ip, unsigned long sp);
bool gflux_local_return_fault(struct gflux_context *context);
bool gflux_local_return_probe(struct gflux_context *context);
void gflux_local_return_probe_notify(void);
void __noreturn gflux_iret_local(unsigned long frame, unsigned int pkru,
				unsigned long fsbase, bool probe);
extern const char __gflux_iret_instruction[];
extern const char __gflux_iret_app_gate[], __gflux_iret_pop[];
#endif
#endif
