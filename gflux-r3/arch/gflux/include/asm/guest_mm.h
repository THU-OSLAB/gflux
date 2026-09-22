/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_GFLUX_GUEST_MM_H
#define _ASM_GFLUX_GUEST_MM_H

#include <linux/types.h>
struct mm_struct;
struct gflux_boot_info;
struct page;
struct gflux_rewrite_pages {
	struct page **pages;
	unsigned long count;
};
int gflux_guest_rewrite_pin(unsigned long address, unsigned long length,
			    struct gflux_rewrite_pages *hold);
void gflux_guest_rewrite_unpin(struct gflux_rewrite_pages *hold);

int gflux_guest_layout_init(const struct gflux_boot_info *boot);
void gflux_guest_layout_selftest(struct mm_struct *mm);
bool gflux_guest_range_valid(unsigned long address, unsigned long length);
bool gflux_guest_data_range_valid(unsigned long address, unsigned long length);
bool gflux_guest_rewrite_conflicts(struct mm_struct *mm, unsigned long start, unsigned long end);
int gflux_arch_mmap_check(unsigned long address, unsigned long length,
			  unsigned long flags);

struct gflux_guest_fault_transaction {
	struct mm_struct *mm;
	unsigned long address;
	bool committed;
	struct gflux_guest_fault_transaction *previous;
};

int gflux_guest_mm_init(struct mm_struct *mm);
void gflux_guest_mm_release(struct mm_struct *mm);
int gflux_guest_mm_switch(struct mm_struct *mm);
int gflux_guest_mm_sync(struct mm_struct *mm, unsigned long address, unsigned long pages);
int gflux_guest_mm_reserve(struct mm_struct *mm, unsigned long address, unsigned long length);
int gflux_guest_mm_rewrite_begin(struct mm_struct *mm, unsigned long address, unsigned long length);
int gflux_guest_mm_rewrite_end(struct mm_struct *mm, unsigned long address, unsigned long length);
int gflux_guest_mm_invalidate(struct mm_struct *mm, unsigned long start, unsigned long end);
void gflux_guest_fault_begin(struct gflux_guest_fault_transaction *transaction,
			    struct mm_struct *mm, unsigned long address);
void gflux_guest_fault_end(struct gflux_guest_fault_transaction *transaction);
int gflux_guest_fault_commit(struct mm_struct *mm, unsigned long address);

#endif
