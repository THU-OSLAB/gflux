/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_GFLUX_MMU_CONTEXT_H
#define _ASM_GFLUX_MMU_CONTEXT_H

#include <asm/mmu.h>
#include <asm/aspace.h>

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
	/* context_switch already owns the active root with IRQs disabled. */
	if (prev == next)
		return;
	BUG_ON(gflux_aspace_switch(next));
}

void activate_mm(struct mm_struct *prev, struct mm_struct *next);
#define activate_mm activate_mm

static inline void enter_lazy_tlb(struct mm_struct *mm, struct task_struct *tsk)
{
	/* context_switch()/kthread_unuse_mm() retain active_mm with mm_count.
	 * Keep its hardware root and R0 active reference until switch_mm()
	 * replaces them, before finish_task_switch() drops the borrowed mm.
	 * R0 still targets this CPU for all invalidations of the borrowed root.
	 */
	BUILD_BUG_ON(!IS_ENABLED(CONFIG_MMU_LAZY_TLB_REFCOUNT));
}
#define enter_lazy_tlb enter_lazy_tlb

#include <asm-generic/mmu_context.h>

#endif /* _ASM_GFLUX_MMU_CONTEXT_H */
