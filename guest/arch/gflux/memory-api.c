// SPDX-License-Identifier: GPL-2.0
#include <linux/init.h>
#include <linux/mm.h>
#include <asm/gflux-memory-api.h>

void __init arch_zone_limits_init(unsigned long *max_zone_pfn)
{
	gflux_zone_limits_init(max_zone_pfn);
}
