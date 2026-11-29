/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
#ifndef _FLUX_MM_H
#define _FLUX_MM_H

#ifdef __KERNEL__
#include <linux/types.h>
#else
#include <stdbool.h>
#endif

#define FLUX_MM_FEATURE_HUGETLB_PMD_SHARE 1UL
#define FLUX_MM_FEATURE_UPF_DOMAIN 2UL
#define FLUX_MM_FEATURE_UINTR 4UL

struct flux_mpk_base_map {
	unsigned long start;
	unsigned long end;
};

struct flux_mm_smaps_stats {
	unsigned long long start;
	unsigned long long end;
	unsigned long long size;
	unsigned long long resident;
	unsigned long long pss;
	unsigned long long pss_dirty;
	unsigned long long pss_anon;
	unsigned long long pss_file;
	unsigned long long pss_shmem;
	unsigned long long shared_clean;
	unsigned long long shared_dirty;
	unsigned long long private_clean;
	unsigned long long private_dirty;
	unsigned long long referenced;
	unsigned long long anonymous;
	unsigned long long ksm;
	unsigned long long lazyfree;
	unsigned long long anonymous_thp;
	unsigned long long shmem_thp;
	unsigned long long file_thp;
	unsigned long long shared_hugetlb;
	unsigned long long private_hugetlb;
	unsigned long long swap;
	unsigned long long swap_pss;
	unsigned long long locked;
	unsigned int nr_vmas;
	int proc_key;
};

struct flux_bind_fork_projection;

#endif
