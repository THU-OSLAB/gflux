/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Linux owns the hardware tables. These hooks fence translations through host
 * before page/table reuse; no host projection or alias-repair path exists.
 */
#ifndef _ASM_GFLUX_TLBFLUSH_H
#define _ASM_GFLUX_TLBFLUSH_H

#include <linux/mm.h>

#ifdef CONFIG_GFLUX_HOST_LINUX
void gflux_flush_tlb_gather(struct mm_struct *mm, unsigned long start,
			   unsigned long end);
#else
void gflux_flush_tlb_gather(struct mm_struct *mm, unsigned long start,
			   unsigned long end);
#endif
extern void flush_tlb_all(void);
extern void flush_tlb_mm(struct mm_struct *mm);
extern void flush_tlb_range(struct vm_area_struct *vma, unsigned long start,
			    unsigned long end);
extern void flush_tlb_page(struct vm_area_struct *vma, unsigned long address);
extern void flush_tlb_kernel_vm(void);
extern void flush_tlb_kernel_range(unsigned long start, unsigned long end);
extern void __flush_tlb_one(unsigned long addr);

#endif /* _ASM_GFLUX_TLBFLUSH_H */
