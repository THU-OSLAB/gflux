/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_GFLUX_HOST_SPARSEMEM_H
#define _ASM_GFLUX_HOST_SPARSEMEM_H

#ifdef CONFIG_SPARSEMEM
#define MAX_PHYSMEM_BITS 57

#if defined(CONFIG_SPARSEMEM_EXTREME) && !defined(CONFIG_MEMORY_HOTPLUG)
/*
 * RAM is registered once at boot; memory_end is its exclusive limit.
 * Size the first-level array for reachable PFNs, while retaining the
 * architecture's full section-number width in struct page.
 */
extern unsigned long memory_end;
#define NR_SECTION_ROOTS DIV_ROUND_UP(memory_end, (1UL << SECTION_SIZE_BITS) * SECTIONS_PER_ROOT)
#endif
#endif /* CONFIG_SPARSEMEM */

#endif /* _ASM_GFLUX_HOST_SPARSEMEM_H */
