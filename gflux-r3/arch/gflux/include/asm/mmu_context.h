/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_GFLUX_MMU_CONTEXT_H
#define _ASM_GFLUX_MMU_CONTEXT_H

#include <asm/mmu.h>
#ifdef CONFIG_GFLUX_EXECUTABLE
#include <asm/guest_mm.h>
#endif

struct mm_struct;
struct task_struct;

extern int init_new_context(struct task_struct *tsk, struct mm_struct *mm);
#define init_new_context init_new_context

extern void destroy_context(struct mm_struct *mm);
#define destroy_context destroy_context

#include <asm/mm_hooks.h>

static inline void switch_mm(struct mm_struct *prev,
			     struct mm_struct *next,
			     struct task_struct *tsk)
{
#ifdef CONFIG_GFLUX_EXECUTABLE
	BUG_ON(gflux_guest_mm_switch(next));
#endif
}

void activate_mm(struct mm_struct *prev, struct mm_struct *next);
#define activate_mm activate_mm

#ifdef CONFIG_GFLUX_EXECUTABLE
static inline void enter_lazy_tlb(struct mm_struct *mm, struct task_struct *tsk)
{
	BUG_ON(gflux_guest_mm_switch(NULL));
}
#define enter_lazy_tlb enter_lazy_tlb
#endif

#include <asm-generic/mmu_context.h>

#endif /* _ASM_GFLUX_MMU_CONTEXT_H */
