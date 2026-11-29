/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_GFLUX_LINUX_TLBFLUSH_H
#define _ASM_GFLUX_LINUX_TLBFLUSH_H

/* PTE writers retire shadow translations synchronously; software walks do
 * not cache translations. Host munmap invalidates kernel vmalloc aliases.
 */
#define flush_tlb_all() barrier()
#define flush_tlb_mm(mm) do { (void)(mm); barrier(); } while (0)
#define flush_tlb_range(vma, start, end) \
	do { (void)(vma); (void)(start); (void)(end); barrier(); } while (0)
#define flush_tlb_page(vma, addr) \
	do { (void)(vma); (void)(addr); barrier(); } while (0)
#define flush_tlb_kernel_vm() barrier()
#define flush_tlb_kernel_range(start, end) \
	do { (void)(start); (void)(end); barrier(); } while (0)
#define __flush_tlb_one(addr) do { (void)(addr); barrier(); } while (0)

#endif /* _ASM_GFLUX_LINUX_TLBFLUSH_H */
