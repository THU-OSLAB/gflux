/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_GFLUX_ASPACE_H
#define _ASM_GFLUX_ASPACE_H

#include <linux/types.h>
struct mm_struct;
struct gflux_boot_info;
struct page;
struct gflux_rewrite_pages {
	struct page **pages;
	unsigned long count;
};
int gflux_rewrite_pin(unsigned long address, unsigned long length,
			    struct gflux_rewrite_pages *hold);
void gflux_rewrite_unpin(struct gflux_rewrite_pages *hold);

int gflux_layout_init(const struct gflux_boot_info *boot);
void gflux_layout_selftest(struct mm_struct *mm);
bool gflux_range_valid(unsigned long address, unsigned long length);
bool gflux_data_range_valid(unsigned long address, unsigned long length);
bool gflux_rewrite_conflicts(struct mm_struct *mm, unsigned long start, unsigned long end);
int gflux_arch_mmap_check(unsigned long address, unsigned long length,
			  unsigned long flags);

struct gflux_fault_sync_ctx {
	struct mm_struct *mm;
	unsigned long address;
	bool committed;
	struct gflux_fault_sync_ctx *previous;
};

int gflux_aspace_init(struct mm_struct *mm);
void gflux_aspace_release(struct mm_struct *mm);
int gflux_aspace_switch(struct mm_struct *mm);
int gflux_aspace_sync(struct mm_struct *mm, unsigned long address, unsigned long pages);
int gflux_aspace_reserve(struct mm_struct *mm, unsigned long address, unsigned long length);
int gflux_aspace_rewrite_begin(struct mm_struct *mm, unsigned long address, unsigned long length);
int gflux_aspace_rewrite_end(struct mm_struct *mm, unsigned long address, unsigned long length);
int gflux_aspace_invalidate(struct mm_struct *mm, unsigned long start, unsigned long end);
void gflux_fault_sync_begin(struct gflux_fault_sync_ctx *transaction,
			    struct mm_struct *mm, unsigned long address);
void gflux_fault_sync_end(struct gflux_fault_sync_ctx *transaction);
int gflux_fault_sync_commit(struct mm_struct *mm, unsigned long address);

#endif
