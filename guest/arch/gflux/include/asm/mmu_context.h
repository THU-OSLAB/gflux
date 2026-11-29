/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_GFLUX_MMU_CONTEXT_H
#define _ASM_GFLUX_MMU_CONTEXT_H

#include <asm/mmu.h>
#ifndef CONFIG_GFLUX_HOST_LINUX
#include <asm/aspace.h>
#endif

struct mm_struct;
struct task_struct;

extern int init_new_context(struct task_struct *tsk, struct mm_struct *mm);
#define init_new_context init_new_context

extern void destroy_context(struct mm_struct *mm);
#define destroy_context destroy_context

#include <asm/mm_hooks.h>

#ifdef CONFIG_GFLUX_HOST_LINUX
static inline void switch_mm(struct mm_struct *prev, struct mm_struct *next,
			     struct task_struct *tsk)
{
}
#else
static inline void switch_mm(struct mm_struct *prev,
			     struct mm_struct *next,
			     struct task_struct *tsk)
{
	/* context_switch already owns the active root with IRQs disabled. */
	if (prev == next && gflux_aspace_is_active(next))
		return;
	BUG_ON(gflux_aspace_switch(next));
}
#endif
void activate_mm(struct mm_struct *prev, struct mm_struct *next);
#define activate_mm activate_mm

#ifndef CONFIG_GFLUX_HOST_LINUX
static inline void enter_lazy_tlb(struct mm_struct *mm, struct task_struct *tsk)
{
	/* Linux retains the borrowed software reference with mm_count. host
	 * switches CR3 to the permanent kernel root before dropping residency:
	 * this CPU can no longer use any cached App translation of that mm.
	 * Private invalidations therefore accumulate in the mm generation while
	 * we are quiescent. A later bind validates it before selecting the tag,
	 * even if Linux's prev/next active_mm pointers happen to be equal.
	 * Shared kernel mappings still synchronously invalidate every CPU.
	 */
	BUILD_BUG_ON(!IS_ENABLED(CONFIG_MMU_LAZY_TLB_REFCOUNT));
	BUG_ON(gflux_aspace_switch(NULL));
}
#define enter_lazy_tlb enter_lazy_tlb
#endif
#include <asm-generic/mmu_context.h>

#endif /* _ASM_GFLUX_MMU_CONTEXT_H */
