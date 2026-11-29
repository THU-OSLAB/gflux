/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_GFLUX_MMU_H
#define _ASM_GFLUX_MMU_H

#ifndef __ASSEMBLY__
#include <linux/errno.h>
#include <linux/types.h>

struct mm_struct;
struct vm_area_struct;

typedef struct {
	int proc_key;
	atomic64_t pte_epoch;
	unsigned long vdso;
} mm_context_t;

#define INIT_MM_CONTEXT(name) .context.proc_key = 0

bool gflux_user_alias_addr_valid(unsigned long addr);
bool gflux_user_pte_present(struct mm_struct *mm, unsigned long addr);
bool gflux_repair_present_user_alias_atomic(struct mm_struct *mm,
					   unsigned long addr,
					   unsigned int flags);
/* Caller holds mmap_lock or the faulting VMA's read lock. */
bool gflux_repair_present_user_alias_locked(struct mm_struct *mm,
					   unsigned long addr);
void gflux_ensure_alias(struct mm_struct *mm, unsigned long addr);
void gflux_publish_fault(struct vm_area_struct *vma, unsigned long addr, bool slow);
void gflux_revoke_aspace(struct mm_struct *mm);
int gflux_ensure_kernel_vmalloc_alias(unsigned long addr, bool write);

#endif

#endif /* _ASM_GFLUX_MMU_H */
