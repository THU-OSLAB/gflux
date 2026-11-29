/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_GFLUX_TLB_H
#define _ASM_GFLUX_TLB_H

#include <linux/mm.h>
#include <asm/tlbflush.h>
#ifdef CONFIG_GFLUX_HOST_LINUX
/*
 * These PTEs are a software authority, not hardware-walked page tables.
 * Each gather revokes its changed host aliases before freeing its pages;
 * the host kernel completes the corresponding hardware TLB invalidation.
 * Promoting concurrent gathers to fullmm would discard unrelated aliases
 * and make parallel madvise users repeatedly fault on each other's pages.
 * Genuine fullmm teardown and explicit need_flush_all remain unchanged.
 */
#define arch_tlb_should_force_fullmm(tlb) false
#include <asm-generic/tlb.h>
#else
#include <asm/ptpool.h>

static inline void __tlb_remove_table(void *table)
{
	if (folio_test_pgtable(page_folio(virt_to_page(table))))
		pagetable_dtor(virt_to_ptdesc(table));
	gflux_pt_free(table);
}
/* The generic flush also handles fullmm forced by concurrent PTE gathers. */
#include <asm-generic/tlb.h>
#endif

#endif /* _ASM_GFLUX_TLB_H */
