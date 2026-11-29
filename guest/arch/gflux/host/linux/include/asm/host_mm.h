/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_GFLUX_HOST_MM_H
#define _ASM_GFLUX_HOST_MM_H

#include <gflux/linux/mmap.h>

/*
 * Implemented by host/$(GFLUX_HOST), selected at link time.
 * Return the existing raw negative errno / address-space handle semantics.
 * These calls do not switch TLS or alter IRQ state.
  */
void gflux_host_mm_init(void);
void gflux_host_mm_exit(void);
long gflux_host_mm_reserve_alias_range(unsigned long addr, unsigned long len,
				      bool shared);
int gflux_host_mm_copy_mm(bool for_fork);
int gflux_host_mm_release_mm(int proc_key);
int gflux_host_mm_switch_mm(int to, int from);
int gflux_host_mm_alias_pages(unsigned long va, unsigned long src,
			     unsigned long nr, int prot, bool shared,
			     bool nowait);
int gflux_host_mm_alias_repeated_pages(unsigned long va, unsigned long src,
				      unsigned long nr, int prot, bool shared);
int gflux_host_mm_alias_kernel_page_checked(unsigned long va, unsigned long src,
					   int prot, bool nowait,
					   unsigned long pte_addr,
					   unsigned long long pte,
					   unsigned long long mask);
int gflux_host_mm_unalias_user_mm(int proc_key);
int gflux_host_mm_flush_user_mm(int proc_key);
int gflux_host_mm_unalias_pages(int proc_key, unsigned long va,
			       unsigned long nr);
int gflux_host_mm_unalias_kernel_pages(unsigned long va, unsigned long nr);
int gflux_host_mm_fork_alias_begin(int proc_key);
int gflux_host_mm_fork_alias_end(int proc_key);
int gflux_host_mm_get_base_maps(struct gflux_base_map *maps,
			       unsigned int capacity, unsigned int *nr);
int gflux_host_mm_get_app_maps(int proc_key, struct gflux_base_map *maps,
			      unsigned int capacity, unsigned int *nr);
int gflux_host_mm_get_app_smaps(int proc_key, struct gflux_mm_smaps_stats *stats);
long gflux_host_mm_features(void);
int gflux_host_mm_bind_fork_projection(
	const struct gflux_bind_fork_projection *projection);

#endif
