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

typedef struct {
	u64 aspace_handle;
	struct mutex return_mutex;
	struct ida *return_slots;
	/* App-visible dynamic return targets must never be shared across mms. */
	struct page *runtime_header;
	unsigned long vdso;
} mm_context_t;

bool gflux_user_alias_addr_valid(unsigned long addr);

#endif

#ifndef __ASSEMBLY__
struct vm_area_struct;
struct page;
void gflux_runtime_file_rmap(struct vm_area_struct *vma, struct page *page);
#endif

#endif /* _ASM_GFLUX_MMU_H */
