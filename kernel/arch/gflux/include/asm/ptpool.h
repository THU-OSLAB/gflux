/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_GFLUX_PTPOOL_H
#define _ASM_GFLUX_PTPOOL_H

#include <linux/types.h>

struct mm_struct;
struct gflux_boot_info;

void gflux_pt_boot_info(const struct gflux_boot_info *boot);
void gflux_pt_reserve(void);
void gflux_pt_init(void);
void *gflux_pt_alloc(struct mm_struct *mm, unsigned int level);
void *gflux_pt_alloc_reclaim(struct mm_struct *mm, unsigned int level);
void gflux_pt_free(void *table);
bool gflux_pt_frame(unsigned long physical);
bool gflux_pt_overlaps(unsigned long physical, unsigned long size);
unsigned long gflux_pt_link(void *slot, unsigned long entry, unsigned int level);
unsigned long gflux_pt_exchange(void *slot, unsigned long entry);
#if defined(CONFIG_GFLUX_SELFTEST) || defined(CONFIG_DEBUG_VM)
void gflux_pt_check_mapping(struct mm_struct *mm, unsigned long addr,
			    void *ptep, unsigned int nr);
#else
static inline void gflux_pt_check_mapping(struct mm_struct *mm, unsigned long addr,
					 void *ptep, unsigned int nr) { }
#endif
void gflux_pt_assert_reclaimed(struct mm_struct *mm);

#endif
