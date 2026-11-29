/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_GFLUX_MMU_H
#define _ASM_GFLUX_MMU_H

#ifndef __ASSEMBLY__
#include <linux/errno.h>
#include <linux/mutex.h>
#include <linux/seqlock.h>

struct mm_struct;
struct task_struct;
struct srcu_struct;
struct ida;
struct page;
int gflux_arch_mmap_check(unsigned long address, unsigned long length,
			  unsigned long flags);
#define arch_mmap_check gflux_arch_mmap_check
struct gflux_exec_policy;

typedef struct {
	u64 aspace_handle;
	struct mutex return_mutex;
	struct ida *return_slots;
	/* App-visible dynamic return targets must never be shared across mms. */
	struct page *runtime_header;
	unsigned long vdso;
} mm_context_t;

/* No architecture policy stands between a VMA and a user access: the
 * application owns its own page tables.
 */
#define arch_vma_access_permitted arch_vma_access_permitted
static inline bool arch_vma_access_permitted(struct vm_area_struct *vma,
					     bool write, bool execute,
					     bool foreign)
{
	return true;
}

bool gflux_user_alias_addr_valid(unsigned long addr);
bool gflux_user_pte_present(struct mm_struct *mm, unsigned long addr);

#endif

#endif /* _ASM_GFLUX_MMU_H */
