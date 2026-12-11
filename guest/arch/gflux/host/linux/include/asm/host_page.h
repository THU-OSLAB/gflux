/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_GFLUX_HOST_PAGE_H
#define _ASM_GFLUX_HOST_PAGE_H

/* Match x86 Linux: data is NX unless the task requests READ_IMPLIES_EXEC. */
#define VMA_DATA_DEFAULT_FLAGS VMA_DATA_FLAGS_TSK_EXEC

#ifndef __ASSEMBLY__
#ifdef CONFIG_HAVE_ARCH_PFN_VALID
#include <gflux/linux/layout.h>

/* bootmem registers one contiguous bank, possibly split between NUMA nodes.
 * The final partial pageblock keeps its descriptors when free_unused_memmap()
 * releases the tail. A future discontiguous layout must describe its holes.
 */
#define GFLUX_FIRST_PFN (GFLUX_PHYS_BASE >> PAGE_SHIFT)
extern unsigned long gflux_memmap_end_pfn;
static inline int pfn_valid(unsigned long pfn)
{
	return pfn >= GFLUX_FIRST_PFN && pfn < gflux_memmap_end_pfn;
}
#define pfn_valid pfn_valid

/* Skip the 112 TiB virtual hole below the first physical page. */
#define for_each_valid_pfn(pfn, start, end) \
	for ((pfn) = max_t(unsigned long, (start), GFLUX_FIRST_PFN); \
	     (pfn) < min_t(unsigned long, (end), gflux_memmap_end_pfn); (pfn)++)
#endif

#define PAGE_OFFSET (memory_start)

#define __va(x) ((void *)((unsigned long)(x)))
#define __pa(x) ((unsigned long)(x))

#define virt_addr_valid(kaddr)                       \
	(((void *)(kaddr) >= (void *)PAGE_OFFSET) && \
	 ((void *)(kaddr) < (void *)memory_end))
#endif

#endif /* _ASM_GFLUX_HOST_PAGE_H */
