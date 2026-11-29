/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_GFLUX_TLB_H
#define _ASM_GFLUX_TLB_H

#include <linux/mm.h>
#include <asm/tlbflush.h>
#include <asm/ptpool.h>

static inline void __tlb_remove_table(void *table)
{
	if (folio_test_pgtable(page_folio(virt_to_page(table))))
		pagetable_dtor(virt_to_ptdesc(table));
	gflux_pt_free(table);
}
/* The generic flush also handles fullmm forced by concurrent PTE gathers. */
#include <asm-generic/tlb.h>

#endif /* _ASM_GFLUX_TLB_H */
