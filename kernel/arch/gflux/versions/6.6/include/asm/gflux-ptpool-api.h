/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_GFLUX_PTPOOL_API_H
#define _ASM_GFLUX_PTPOOL_API_H

#define gflux_pt_pte_ctor(mm, pt) pagetable_pte_ctor(pt)
#define gflux_pt_pmd_ctor(mm, pt) pagetable_pmd_ctor(pt)
#define gflux_pt_pte_dtor(pt) pagetable_pte_dtor(pt)
#define gflux_pt_pmd_dtor(pt) pagetable_pmd_dtor(pt)
#define gflux_pt_pte_retire(tlb, page) do { \
	pagetable_pte_dtor(page_ptdesc(page)); \
	tlb_remove_table(tlb, page_address(page)); \
} while (0)
#define gflux_pt_pmd_retire(tlb, table) do { \
	pagetable_pmd_dtor(virt_to_ptdesc(table)); \
	tlb_remove_table(tlb, table); \
} while (0)

static inline void gflux_pt_rcu_dtor(void *table)
{
	/* The 6.6 callers have already run the level-specific destructor. */
}

#endif
