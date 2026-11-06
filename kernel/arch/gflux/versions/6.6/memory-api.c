// SPDX-License-Identifier: GPL-2.0
#include <linux/init.h>
#include <linux/mm.h>
#include <linux/memblock.h>
#include <asm/gflux-memory-api.h>

void __init gflux_seed_mapnr(unsigned long pages)
{
	set_max_mapnr(pages);
}

void __init gflux_sparse_init(void)
{
	sparse_init();
}

void __init gflux_zone_init(void)
{
	unsigned long limits[MAX_NR_ZONES] = { 0 };

	gflux_zone_limits_init(limits);
	free_area_init(limits);
}

void __init mem_init(void)
{
	memblock_free_all();
}
