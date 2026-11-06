/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_GFLUX_PGALLOC_COMPAT_H
#define _ASM_GFLUX_PGALLOC_COMPAT_H
#define gflux_pte_free_tlb(tlb, pt) do { \
	pagetable_pte_dtor(pt); \
	tlb_remove_page_ptdesc(tlb, pt); \
} while (0)
#define gflux_pmd_free_tlb(tlb, pt) do { \
	pagetable_pmd_dtor(pt); \
	tlb_remove_page_ptdesc(tlb, pt); \
} while (0)
#endif
