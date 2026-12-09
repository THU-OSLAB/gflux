/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_GFLUX_MM_HOOKS_H
#define _ASM_GFLUX_MM_HOOKS_H

#include <asm/mmu.h>

struct vm_area_struct;

static inline int arch_dup_mmap(struct mm_struct *oldmm, struct mm_struct *mm)
{
	return 0;
}

static inline void arch_exit_mmap(struct mm_struct *mm)
{
	/* Retire the application root before freeing its backing pages. */
	if (mm->context.aspace_id)
		gflux_revoke_aspace(mm);
}

/* The guest PTE has no protection keys. */
static inline bool arch_vma_access_permitted(struct vm_area_struct *vma,
					     bool write, bool execute, bool foreign)
{
	return true;
}

#endif /* _ASM_GFLUX_MM_HOOKS_H */
