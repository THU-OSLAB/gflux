// SPDX-License-Identifier: GPL-2.0
#include <linux/errno.h>
#include <asm/host_mm.h>
#include "mm.h"

long gflux_host_mm_reserve_alias_range(unsigned long addr, unsigned long len,
				      bool shared)
{
	return gflux_host_dev_reserve_alias_range(addr, len, shared);
}

int gflux_host_mm_copy_mm(bool for_fork)
{
	return gflux_host_dev_copy_mm(for_fork);
}

int gflux_host_mm_release_mm(int proc_key)
{
	return gflux_host_dev_release_mm(proc_key);
}

int gflux_host_mm_switch_mm(int to, int from)
{
	return gflux_host_dev_switch_mm(to, from);
}

int gflux_host_mm_alias_pages(unsigned long va, unsigned long src,
			     unsigned long nr, int prot, bool shared,
			     bool nowait)
{
	return gflux_host_dev_alias_pages(va, src, nr, prot, shared, nowait);
}

int gflux_host_mm_alias_repeated_pages(unsigned long va, unsigned long src,
				      unsigned long nr, int prot, bool shared)
{
	return gflux_host_dev_alias_repeated_pages(va, src, nr, prot, shared);
}

int gflux_host_mm_alias_kernel_page_checked(unsigned long va, unsigned long src,
					   int prot, bool nowait,
					   unsigned long pte_addr,
					   unsigned long long pte,
					   unsigned long long mask)
{
	return gflux_host_dev_alias_kernel_page_checked(va, src, prot, nowait,
						       pte_addr, pte, mask);
}

int gflux_host_mm_unalias_user_mm(int proc_key)
{
	return gflux_host_dev_unalias_user_mm(proc_key);
}

int gflux_host_mm_flush_user_mm(int proc_key)
{
	return gflux_host_dev_flush_user_mm(proc_key);
}

int gflux_host_mm_unalias_pages(int proc_key, unsigned long va, unsigned long nr)
{
	return gflux_host_dev_unalias_pages(proc_key, va, nr);
}

int gflux_host_mm_unalias_kernel_pages(unsigned long va, unsigned long nr)
{
	return gflux_host_dev_unalias_kernel_pages(va, nr);
}

int gflux_host_mm_fork_alias_begin(int proc_key)
{
	return gflux_host_dev_fork_alias_begin(proc_key);
}

int gflux_host_mm_fork_alias_end(int proc_key)
{
	return gflux_host_dev_fork_alias_end(proc_key);
}

int gflux_host_mm_get_base_maps(struct gflux_base_map *maps,
			       unsigned int capacity, unsigned int *nr)
{
	return gflux_host_dev_get_base_maps(maps, capacity, nr);
}

int gflux_host_mm_get_app_maps(int proc_key, struct gflux_base_map *maps,
			      unsigned int capacity, unsigned int *nr)
{
	return gflux_host_dev_get_app_maps(proc_key, maps, capacity, nr);
}

int gflux_host_mm_get_app_smaps(int proc_key, struct gflux_mm_smaps_stats *stats)
{
	return gflux_host_dev_get_app_smaps(proc_key, stats);
}

long gflux_host_mm_features(void)
{
	return gflux_host_dev_call_mm(GFLUX_DEV_IO_MM_FEATURES, 0);
}

int gflux_host_mm_bind_fork_projection(
	const struct gflux_bind_fork_projection *projection)
{
	return gflux_host_dev_call_mm(GFLUX_DEV_IO_BIND_FORK_PROJECTION,
				     projection);
}
