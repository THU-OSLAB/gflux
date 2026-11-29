/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
#ifndef _GFLUX_MM_H
#define _GFLUX_MM_H

#include <linux/types.h>

#define GFLUX_MM_FEATURE_HUGETLB_PMD_SHARE 1UL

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
	__u32 prot; /* PROT_READ/WRITE/EXEC */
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

#define GFLUX_PTE_MAX_ENTRIES 16

/* PTE requests use one epoch for every entry. A zero-entry revoke seals
 * the address space and invalidates the whole root before returning.
 */
struct gflux_pte_batch {
	__u64 entries;
	__u64 epoch;
	__u32 count;
	__u32 proc_key;
};

struct gflux_pte_publish_entry {
	__u64 va;
	__u64 hva; /* Source in the registered guest direct map. */
	__u32 nr;
	__u32 prot;
};

struct gflux_pte_revoke_entry {
	__u64 va;
	__u64 nr;
};

_Static_assert(sizeof(struct gflux_pte_batch) == 24, "gflux_pte_batch size");
_Static_assert(sizeof(struct gflux_pte_publish_entry) == 24, "gflux_pte_publish_entry size");
_Static_assert(sizeof(struct gflux_pte_revoke_entry) == 16, "gflux_pte_revoke_entry size");
_Static_assert(sizeof(struct gflux_alias_args) == 64, "gflux_alias_args size");

#endif
