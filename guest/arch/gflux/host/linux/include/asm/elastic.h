/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_GFLUX_ELASTIC_H
#define _ASM_GFLUX_ELASTIC_H
#include <linux/types.h>
struct page;
struct zone;
void gflux_elastic_bootmem(unsigned long base, unsigned long size);
struct page *gflux_elastic_alloc(struct zone *zone, unsigned int order, gfp_t gfp);
bool gflux_elastic_contains(struct page *page);
bool gflux_elastic_free(struct page *page, unsigned int order);

struct gflux_elastic_snapshot {
	unsigned int capacity_mb;
	unsigned int target_mb;
	unsigned int resident_mb;
	unsigned int free_pages;
	bool enabled;
};

int gflux_elastic_resize(unsigned int mb, unsigned int migration_budget);
void gflux_elastic_snapshot(struct gflux_elastic_snapshot *snapshot);

#endif
