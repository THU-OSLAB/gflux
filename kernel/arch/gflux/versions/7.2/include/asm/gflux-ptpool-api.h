/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_GFLUX_PTPOOL_API_H
#define _ASM_GFLUX_PTPOOL_API_H

#define gflux_pt_pte_ctor(mm, pt) pagetable_pte_ctor(mm, pt)
#define gflux_pt_pmd_ctor(mm, pt) pagetable_pmd_ctor(mm, pt)
#define gflux_pt_pte_dtor(pt) pagetable_dtor(pt)
#define gflux_pt_pmd_dtor(pt) pagetable_dtor(pt)
#define gflux_pt_pte_retire(tlb, page) tlb_remove_table(tlb, page_address(page))
#define gflux_pt_pmd_retire(tlb, table) tlb_remove_table(tlb, table)

static inline void gflux_pt_rcu_dtor(void *table)
{
	/* Run after RCU readers, then return the frame to the instance pool. */
	if (folio_test_pgtable(page_folio(virt_to_page(table))))
		pagetable_dtor(virt_to_ptdesc(table));
}

#endif
