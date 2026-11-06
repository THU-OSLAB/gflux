/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_FLUX_TLB_H
#define _ASM_FLUX_TLB_H

#include <linux/mm.h>
#include <asm/tlbflush.h>
#ifndef CONFIG_GFLUX_UPF_MM
/*
 * These PTEs are a software authority, not hardware-walked page tables.
 * Each gather revokes its changed host aliases before freeing its pages;
 * the host kernel completes the corresponding hardware TLB invalidation.
 * Promoting concurrent gathers to fullmm would discard unrelated aliases
 * and make parallel madvise users repeatedly fault on each other's pages.
 * Genuine fullmm teardown and explicit need_flush_all remain unchanged.
 */
#define arch_tlb_should_force_fullmm(tlb) false
#endif
#include <asm-generic/tlb.h>

#endif /* _ASM_FLUX_TLB_H */
