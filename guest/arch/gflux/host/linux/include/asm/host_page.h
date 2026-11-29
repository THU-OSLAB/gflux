/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_GFLUX_HOST_PAGE_H
#define _ASM_GFLUX_HOST_PAGE_H

/* Match x86 Linux: data is NX unless the task requests READ_IMPLIES_EXEC. */
#define VMA_DATA_DEFAULT_FLAGS VMA_DATA_FLAGS_TSK_EXEC

#ifndef __ASSEMBLY__
#define PAGE_OFFSET (memory_start)

#define __va(x) ((void *)((unsigned long)(x)))
#define __pa(x) ((unsigned long)(x))

#define virt_addr_valid(kaddr)                       \
	(((void *)(kaddr) >= (void *)PAGE_OFFSET) && \
	 ((void *)(kaddr) < (void *)memory_end))
#endif

#endif /* _ASM_GFLUX_HOST_PAGE_H */
