/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_GFLUX_HOST_PAGE_H
#define _ASM_GFLUX_HOST_PAGE_H

/* Match x86 Linux: data is NX unless the task requests READ_IMPLIES_EXEC. */
#define VMA_DATA_DEFAULT_FLAGS VMA_DATA_FLAGS_TSK_EXEC

#ifndef __ASSEMBLY__
/* Keep single-page clears, including page tables, on the inline path. */
void gflux_clear_pages(void *addr, unsigned int npages);
static inline void clear_pages(void *addr, unsigned int npages)
{
	if (npages == 1)
		__builtin_memset(addr, 0, PAGE_SIZE);
	else
		gflux_clear_pages(addr, npages);
}
#define clear_pages clear_pages

#define PAGE_OFFSET (memory_start)

#define __va(x) ((void *)((unsigned long)(x)))
#define __pa(x) ((unsigned long)(x))

#define virt_addr_valid(kaddr)                       \
	(((void *)(kaddr) >= (void *)PAGE_OFFSET) && \
	 ((void *)(kaddr) < (void *)memory_end))
#endif

#endif /* _ASM_GFLUX_HOST_PAGE_H */
