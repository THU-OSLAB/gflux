/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_GFLUX_SPARSEMEM_H
#define _ASM_GFLUX_SPARSEMEM_H

#include <linux/types.h>
#ifndef CONFIG_GFLUX_HOST_LINUX
#include <gflux/uos/abi.h>
#endif

#ifdef CONFIG_GFLUX_HOST_LINUX
#ifdef CONFIG_SPARSEMEM
/*
 * generic non-linear memory support:
 *
 * 1) we will not split memory into more chunks than will fit into the flags
 *    field of the struct page
 *
 * SECTION_SIZE_BITS		2^n: size of each section
 * MAX_PHYSMEM_BITS		2^n: max size of physical address space
 *
 */

#define SECTION_SIZE_BITS 28 /* 256MB */
#define MAX_PHYSMEM_BITS 57

#endif /* CONFIG_SPARSEMEM */
#else
#ifdef CONFIG_SPARSEMEM
/*
 * generic non-linear memory support:
 *
 * 1) we will not split memory into more chunks than will fit into the flags
 *    field of the struct page
 *
 * SECTION_SIZE_BITS		2^n: size of each section
 * MAX_PHYSMEM_BITS		2^n: max size of physical address space
 *
 */

/* Keep 256-MiB sections for the supported MAX_ORDER=16 allocations.
 * With SPARSEMEM_EXTREME, size the root directory for the existing host
 * admission ceiling instead of the inherited 57-bit address space, which
 * otherwise costs 16 MiB per guest regardless of its online RAM size.
 * No Linux subsystem, allocation order or application interface is removed.
 */
#define SECTION_SIZE_BITS 28
#define MAX_PHYSMEM_BITS GFLUX_MAX_PHYS_BITS

#endif /* CONFIG_SPARSEMEM */
#endif

#endif /* _ASM_GFLUX_SPARSEMEM_H */
