/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_GFLUX_MEMORY_API_H
#define _ASM_GFLUX_MEMORY_API_H
void gflux_zone_limits_init(unsigned long *max_zone_pfn);

/* mm_core_init_early() initializes mem_map, sparse sections and zones;
 * mm_core_init() releases memblock. The architecture supplies only limits. */
static inline void gflux_seed_mapnr(unsigned long pages)
{
}
static inline void gflux_sparse_init(void)
{
}
static inline void gflux_zone_init(void)
{
}
#endif
