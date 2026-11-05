// SPDX-License-Identifier: GPL-2.0
#include <linux/errno.h>
#include <asm/host_mm.h>
#include "mm.h"
#ifdef CONFIG_GFLUX_UPF_MM
#include <asm/upf.h>
#include <flux/layout.h>
#endif

int flux_host_mm_upf_setup(struct flux_upf_setup *setup)
{
	return flux_host_dev_call_mm(FLUX_DEV_IO_UPF_SETUP, setup);
}

int flux_host_mm_upf_switch(struct flux_upf_switch *request)
{
	return flux_host_dev_call_mm(FLUX_DEV_IO_UPF_SWITCH, request);
}
int flux_host_mm_upf_root(struct flux_upf_root *root)
{
	return flux_host_dev_call_mm(FLUX_DEV_IO_UPF_ROOT, root);
}
int flux_host_mm_upf_attach(struct flux_upf_attach *attach)
{
	return flux_host_dev_call_mm(FLUX_DEV_IO_UPF_ATTACH, attach);
}

int flux_host_mm_upf_table(struct flux_upf_table *request)
{
	return flux_host_dev_call_mm(FLUX_DEV_IO_UPF_TABLE, request);
}

long flux_host_mm_reserve_alias_range(unsigned long addr, unsigned long len,
				      bool shared)
{
#ifdef CONFIG_GFLUX_UPF_MM
	return addr < FLUX_RODATA_ADDR && len <= FLUX_RODATA_ADDR - addr ?
		       0 :
		       -EINVAL;
#else
	return flux_host_dev_reserve_alias_range(addr, len, shared);
#endif
}

int flux_host_mm_copy_mm(bool for_fork)
{
	return flux_host_dev_copy_mm(for_fork);
}

int flux_host_mm_release_mm(int proc_key)
{
	return flux_host_dev_release_mm(proc_key);
}

int flux_host_mm_switch_mm(int to, int from)
{
	return flux_host_dev_switch_mm(to, from);
}

int flux_host_mm_alias_pages(unsigned long va, unsigned long src,
			     unsigned long nr, int prot, bool shared,
			     bool nowait)
{
	return flux_host_dev_alias_pages(va, src, nr, prot, shared, nowait);
}

int flux_host_mm_alias_repeated_pages(unsigned long va, unsigned long src,
				      unsigned long nr, int prot, bool shared)
{
	return flux_host_dev_alias_repeated_pages(va, src, nr, prot, shared);
}

int flux_host_mm_alias_kernel_page_checked(unsigned long va, unsigned long src,
					   int prot, bool nowait,
					   unsigned long pte_addr,
					   unsigned long long pte,
					   unsigned long long mask)
{
	return flux_host_dev_alias_kernel_page_checked(va, src, prot, nowait,
						       pte_addr, pte, mask);
}

int flux_host_mm_rekey_aliases(unsigned long va, unsigned long nr, int pkey)
{
#ifdef CONFIG_GFLUX_UPF_MM
	return flux_upf_rekey_range(va, nr, pkey);
#else
	return flux_host_dev_rekey_aliases(va, nr, pkey);
#endif
}

int flux_host_mm_unalias_user_mm(int proc_key)
{
	return flux_host_dev_unalias_user_mm(proc_key);
}

int flux_host_mm_flush_user_mm(int proc_key)
{
	return flux_host_dev_flush_user_mm(proc_key);
}

int flux_host_mm_unalias_pages(int proc_key, unsigned long va, unsigned long nr)
{
	return flux_host_dev_unalias_pages(proc_key, va, nr);
}

int flux_host_mm_unalias_kernel_pages(unsigned long va, unsigned long nr)
{
	return flux_host_dev_unalias_kernel_pages(va, nr);
}

int flux_host_mm_fork_alias_begin(int proc_key)
{
	return flux_host_dev_fork_alias_begin(proc_key);
}

int flux_host_mm_fork_alias_end(int proc_key)
{
	return flux_host_dev_fork_alias_end(proc_key);
}

int flux_host_mm_enable_mpk(void)
{
	return flux_host_dev_enable_mpk();
}

int flux_host_mm_query_app_range(unsigned long start, unsigned long len)
{
	return flux_host_dev_query_app_range(start, len);
}

int flux_host_mm_get_base_maps(struct flux_mpk_base_map *maps,
			       unsigned int capacity, unsigned int *nr)
{
	return flux_host_dev_get_base_maps(maps, capacity, nr);
}

int flux_host_mm_get_app_maps(int proc_key, struct flux_mpk_base_map *maps,
			      unsigned int capacity, unsigned int *nr)
{
	return flux_host_dev_get_app_maps(proc_key, maps, capacity, nr);
}

int flux_host_mm_get_app_smaps(int proc_key, struct flux_mm_smaps_stats *stats)
{
	return flux_host_dev_get_app_smaps(proc_key, stats);
}

long flux_host_mm_features(void)
{
	return flux_host_dev_call_mm(FLUX_DEV_IO_MM_FEATURES, 0);
}

int flux_host_mm_bind_fork_projection(
	const struct flux_bind_fork_projection *projection)
{
	return flux_host_dev_call_mm(FLUX_DEV_IO_BIND_FORK_PROJECTION,
				     projection);
}
