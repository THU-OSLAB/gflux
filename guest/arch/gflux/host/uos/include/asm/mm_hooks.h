/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_GFLUX_MM_HOOKS_H
#define _ASM_GFLUX_MM_HOOKS_H

#include <asm/tlbflush.h>
#include <asm/aspace.h>
#include <asm/runtime.h>

static inline int arch_dup_mmap(struct mm_struct *oldmm, struct mm_struct *mm)
{
	/* Child set_ptes commits into its already-created host root. Generic
	 * dup_mmap() calls flush_tlb_mm(oldmm) before unlocking the parent, on
	 * both success and failure; no second host fork transaction is needed.
	 */
	if (!mm->context.aspace_handle)
		return -EINVAL;
	return gflux_runtime_fork(oldmm, mm);
}

static inline void arch_exit_mmap(struct mm_struct *mm)
{
	BUG_ON(gflux_aspace_invalidate(mm, 0, TASK_SIZE));
}

/* gflux overrides the other hooks in asm-generic/mm_hooks.h. */
static inline bool arch_vma_access_permitted(struct vm_area_struct *vma,
					     bool write, bool execute, bool foreign)
{
	return true;
}

#endif /* _ASM_GFLUX_MM_HOOKS_H */
