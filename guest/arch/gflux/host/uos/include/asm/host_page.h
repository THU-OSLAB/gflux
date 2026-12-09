/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_GFLUX_HOST_PAGE_H
#define _ASM_GFLUX_HOST_PAGE_H

/* Match x86 Linux: data is NX unless the task requests READ_IMPLIES_EXEC. */
#define VMA_DATA_DEFAULT_FLAGS VMA_DATA_FLAGS_TSK_EXEC

/*
 * guest's image and RAM use a biased direct map above TASK_SIZE, still in the
 * lower canonical half for CPL3. PTE PFNs and memblock ranges are physical;
 * kernel pointers must never be used as page-table frame addresses.
 */
#define GFLUX_DIRECT_BASE _AC(0x700000000000, UL)

#ifndef __ASSEMBLY__
static inline bool gflux_pfn_in_ram(unsigned long pfn)
{
	return pfn >= (READ_ONCE(memory_start) >> PAGE_SHIFT) &&
		pfn < (READ_ONCE(memory_end) >> PAGE_SHIFT);
}
extern unsigned long gflux_physical_bias;

#define PAGE_OFFSET	(GFLUX_DIRECT_BASE + memory_start - gflux_physical_bias)

extern unsigned long gflux_seed_virt(unsigned long physical);
static __always_inline void *gflux_phys_virt(unsigned long physical)
{
	/* All VM-owned Seeds precede every private arena. RAM/PT pages keep
	 * the affine path, using the bias load already needed for translation.
	 */
	if (unlikely(physical < gflux_physical_bias))
		return (void *)gflux_seed_virt(physical);
	return (void *)(GFLUX_DIRECT_BASE + physical - gflux_physical_bias);
}
#define __va(x) gflux_phys_virt((unsigned long)(x))
extern unsigned long gflux_image_phys(unsigned long offset);
#define __pa(x) gflux_virt_phys((unsigned long)(x))
static __always_inline unsigned long gflux_virt_phys(unsigned long address)
{
	unsigned long offset = address - GFLUX_DIRECT_BASE;
	/* Data RAM and PT pages keep the affine fast path. Shared image pages
	 * live below the ordinary 128-MiB RAM window, outside struct page.
	 */
	if (unlikely(offset >= 64UL * 1024 * 1024 && offset < 128UL * 1024 * 1024))
		return gflux_image_phys(offset);
	return offset + gflux_physical_bias;
}

#define virt_addr_valid(kaddr)	(((void *)(kaddr) >= (void *)PAGE_OFFSET) && \
				 ((void *)(kaddr) < __va(memory_end)))
#endif

#endif /* _ASM_GFLUX_HOST_PAGE_H */
