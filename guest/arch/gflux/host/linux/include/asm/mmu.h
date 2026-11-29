/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_FLUX_MMU_H
#define _ASM_FLUX_MMU_H

#ifndef __ASSEMBLY__
#include <linux/errno.h>

struct mm_struct;

typedef struct {
	int proc_key;
#ifdef CONFIG_GFLUX_FORK_STATS
	u64 fork_copy_start;
#endif
	unsigned long vdso;
} mm_context_t;

#define INIT_MM_CONTEXT(name) .context.proc_key = 0

bool flux_user_alias_addr_valid(unsigned long addr);
bool flux_user_pte_present(struct mm_struct *mm, unsigned long addr);
bool flux_user_pte_uffd_wp(struct mm_struct *mm, unsigned long addr);
bool flux_repair_present_user_alias_atomic(struct mm_struct *mm,
					   unsigned long addr,
					   unsigned int flags);
bool flux_repair_present_user_alias_blocking(struct mm_struct *mm,
					     unsigned long addr, unsigned int flags);
/* Caller holds mmap_lock or the faulting VMA's read lock. */
bool flux_repair_present_user_alias_locked(struct mm_struct *mm,
					   unsigned long addr);
void flux_ensure_alias(struct mm_struct *mm, unsigned long addr);
int flux_ensure_kernel_vmalloc_alias(unsigned long addr, bool write);

#endif

#endif /* _ASM_FLUX_MMU_H */
