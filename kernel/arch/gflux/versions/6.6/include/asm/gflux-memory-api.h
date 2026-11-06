/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_GFLUX_MEMORY_API_H
#define _ASM_GFLUX_MEMORY_API_H
void gflux_zone_limits_init(unsigned long *max_zone_pfn);
void gflux_seed_mapnr(unsigned long pages);
void gflux_sparse_init(void);
void gflux_zone_init(void);
#endif
