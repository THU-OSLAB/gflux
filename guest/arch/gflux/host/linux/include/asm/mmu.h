/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_GFLUX_MMU_H
#define _ASM_GFLUX_MMU_H

#ifndef __ASSEMBLY__
#include <linux/errno.h>
#include <linux/types.h>

struct mm_struct;
struct vm_area_struct;

typedef struct {
	u32 aspace_id;
	atomic64_t pte_epoch;
	unsigned long vdso;
} mm_context_t;

#define INIT_MM_CONTEXT(name) .context.aspace_id = 0

#ifdef CONFIG_RING2
int gflux_arch_mmap_check(unsigned long addr, unsigned long len, unsigned long flags);
#define arch_mmap_check gflux_arch_mmap_check
#endif

void gflux_publish_fault(struct vm_area_struct *vma, unsigned long addr,
			 unsigned long error, bool slow);
void gflux_revoke_aspace(struct mm_struct *mm);
void gflux_flush_pending_pte_ops(void);

#endif

#endif /* _ASM_GFLUX_MMU_H */
