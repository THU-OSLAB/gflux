/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_FLUX_HOST_MM_H
#define _ASM_FLUX_HOST_MM_H

#include <flux/mm.h>
#include <flux/upf_mm.h>

/*
 * Implemented by host/$(FLUX_HOST), selected at link time.
 * Return the existing raw negative errno / address-space handle semantics.
 * These calls do not switch TLS or alter IRQ state.
  */
void flux_host_mm_init(void);
void flux_host_mm_exit(void);
int flux_host_mm_upf_setup(struct flux_upf_setup *);
int flux_host_mm_upf_root(struct flux_upf_root *);
int flux_host_mm_upf_attach(struct flux_upf_attach *);
int flux_host_mm_upf_switch(struct flux_upf_switch *);
int flux_host_mm_upf_table(struct flux_upf_table *);
long flux_host_mm_reserve_alias_range(unsigned long addr, unsigned long len,
				      bool shared);
int flux_host_mm_copy_mm(bool for_fork);
int flux_host_mm_release_mm(int proc_key);
int flux_host_mm_switch_mm(int to, int from);
int flux_host_mm_alias_pages(unsigned long va, unsigned long src,
			     unsigned long nr, int prot, bool shared,
			     bool nowait);
int flux_host_mm_alias_repeated_pages(unsigned long va, unsigned long src,
				      unsigned long nr, int prot, bool shared);
int flux_host_mm_alias_kernel_page_checked(unsigned long va, unsigned long src,
					   int prot, bool nowait,
					   unsigned long pte_addr,
					   unsigned long long pte,
					   unsigned long long mask);
int flux_host_mm_rekey_aliases(unsigned long va, unsigned long nr, int pkey);
int flux_host_mm_unalias_user_mm(int proc_key);
int flux_host_mm_flush_user_mm(int proc_key);
int flux_host_mm_unalias_pages(int proc_key, unsigned long va,
			       unsigned long nr);
int flux_host_mm_unalias_kernel_pages(unsigned long va, unsigned long nr);
int flux_host_mm_fork_alias_begin(int proc_key);
int flux_host_mm_fork_alias_end(int proc_key);
int flux_host_mm_enable_mpk(void);
int flux_host_mm_query_app_range(unsigned long start, unsigned long len);
int flux_host_mm_get_base_maps(struct flux_mpk_base_map *maps,
			       unsigned int capacity, unsigned int *nr);
int flux_host_mm_get_app_maps(int proc_key, struct flux_mpk_base_map *maps,
			      unsigned int capacity, unsigned int *nr);
int flux_host_mm_get_app_smaps(int proc_key, struct flux_mm_smaps_stats *stats);
long flux_host_mm_features(void);
int flux_host_mm_bind_fork_projection(
	const struct flux_bind_fork_projection *projection);

static inline int flux_host_mm_validate_app_range(unsigned long start,
						  unsigned long len)
{
	int ret = flux_host_mm_query_app_range(start, len);
	return ret < 0 ? ret : 0;
}
#endif
