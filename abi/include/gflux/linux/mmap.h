/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
#ifndef _GFLUX_MM_H
#define _GFLUX_MM_H

#include <linux/types.h>

#define GFLUX_MM_FEATURE_HUGETLB_PMD_SHARE 1UL
#define GFLUX_MM_FEATURE_UPF_DOMAIN 2UL

struct gflux_base_map {
	unsigned long start;
	unsigned long end;
};

struct gflux_mm_smaps_stats {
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

struct gflux_bind_fork_projection;

/*
 * skas page aliasing: install, at each application VA [user_va + i*PAGE), a
 * special (VM_PFNMAP) pte pointing at the same host pfn that currently backs
 * src_va + i*PAGE (the gflux buddy page via its kernel direct-map alias). This
 * gives application memory ONE physical backing shared with the gflux kernel
 * view, so mm features (ksm/numa/hugetlb) and host CPU access stay consistent.
 */
/* Fixed-address inaccessible alias VMA; ioctl returns 0/errno, not a VA. */
struct gflux_alias_reserve_args {
	__u64 user_va;
	__u64 len;
	__u32 flags; /* GFLUX_ALIAS_F_SHARED only */
	__u32 pad;
};

struct gflux_alias_args {
	__u64 user_va;
	__u64 src_va;
	__u64 nr;
	__u32 prot; /* PROT_READ/WRITE/EXEC and GFLUX_ALIAS_PROT_APP_* */
	__u32 flags;
	__u32 pad;
	__u64 expected_pte_addr;
	__u64 expected_pte;
	__u64 expected_pte_mask;
};

#define GFLUX_ALIAS_F_SHARED 0x1
#define GFLUX_ALIAS_F_NOWAIT 0x2
#define GFLUX_ALIAS_F_CHECK_PTE 0x4
/* All target pages share src_va, resolved once per normal request. */
#define GFLUX_ALIAS_F_REPEAT_SOURCE 0x8
/* Independent application root only. The trusted alias uses PROT_EXEC. */
#define GFLUX_ALIAS_PROT_APP_EXEC (1U << 16)
#define GFLUX_ALIAS_PROT_APP_WRITE (1U << 17)
/* Set only for a readable application leaf covered by a guest user VMA. */
#define GFLUX_ALIAS_PROT_APP_READ (1U << 18)

struct gflux_kernel_unalias_args {
	__u64 user_va;
	__u64 nr;
};

/* Drop stale SKAS host aliases belonging to a non-current gflux mm. */
struct gflux_unalias_args {
	__u64 user_va;
	__u64 nr;
	__u32 proc_key;
	__u32 pad;
};

struct gflux_base_maps {
	unsigned long maps;
	unsigned int capacity;
	unsigned int nr;
};

struct gflux_mm_app_maps {
	unsigned long maps;
	unsigned int capacity;
	unsigned int nr;
	int proc_key;
};

_Static_assert(sizeof(struct gflux_alias_args) == 64, "gflux_alias_args size");
_Static_assert(sizeof(struct gflux_mm_smaps_stats) == 208,
	       "gflux_mm_smaps_stats size");

#endif
