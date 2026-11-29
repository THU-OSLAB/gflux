/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_GFLUX_PGALLOC_COMPAT_H
#define _ASM_GFLUX_PGALLOC_COMPAT_H
#define gflux_pte_free_tlb(tlb, pt) tlb_remove_ptdesc(tlb, pt)
#define gflux_pmd_free_tlb(tlb, pt) tlb_remove_ptdesc(tlb, pt)
#endif
