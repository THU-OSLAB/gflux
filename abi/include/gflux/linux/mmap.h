/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
#ifndef _GFLUX_MM_H
#define _GFLUX_MM_H

#include <linux/types.h>

#define GFLUX_MM_FEATURE_HUGETLB_PMD_SHARE 1UL

/* Map guest RAM into the host execution mm's kernel vmalloc window. */
struct gflux_vmalloc_map {
	__u64 va;
	__u64 hva;
	__u32 nr;
	__u32 prot;
};

#define GFLUX_PTE_MAX_ENTRIES 16

/* PTE requests use one epoch for every entry. A zero-entry revoke seals
 * the address space and invalidates the whole root before returning.
 */
struct gflux_pte_batch {
	__u64 entries;
	__u64 epoch;
	__u32 count;
	__u32 aspace_id;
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
_Static_assert(sizeof(struct gflux_vmalloc_map) == 24, "gflux_vmalloc_map size");

#endif
