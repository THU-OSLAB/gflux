/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_GFLUX_MM_HOOKS_H
#define _ASM_GFLUX_MM_HOOKS_H

#include <asm/mmu.h>

#define arch_dup_mmap(oldmm, mm) 0

static inline void arch_exit_mmap(struct mm_struct *mm)
{
	/* Retire the application root before freeing its backing pages. */
	if (mm->context.aspace_id)
		gflux_revoke_aspace(mm);
}

/* The guest PTE has no protection keys. */
#define arch_vma_access_permitted(vma, write, execute, foreign) \
	((void)(vma), (void)(write), (void)(execute), (void)(foreign), true)

#endif /* _ASM_GFLUX_MM_HOOKS_H */
