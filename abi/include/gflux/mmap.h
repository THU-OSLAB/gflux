/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
#ifndef _GFLUX_MM_H
#define _GFLUX_MM_H

#include <linux/types.h>

/* Map guest RAM into the guest vmalloc window in the host mm. */
#define GFLUX_VMALLOC_MAX_PAGES 32

struct gflux_vmalloc_map {
	__u64 va;
	__u64 hva;
	__u32 nr;
	__u32 prot;
};

#define GFLUX_PTE_MAX_ENTRIES 16

/* One operation of a PTE batch with its own epoch. MODIFY publishes or
 * upgrades a range from the guest direct map (hva/prot). REVOKE removes
 * mappings and WRPROTECT removes only write access. Both use epoch as
 * the watermark floor and ignore hva/prot. The host writes
 * status for each op: 0 on success, negative errno when a modify entry
 * could not be committed (retry by resampling the guest PTE).
 */
enum {
	GFLUX_PTE_OP_MODIFY = 1,
	GFLUX_PTE_OP_REVOKE = 2,
	GFLUX_PTE_OP_WRPROTECT = 3,
};

struct gflux_pte_op {
	__u64 va;
	__u64 nr;
	__u64 hva;
	__u64 epoch;
	__u32 prot;
	__u32 kind;
	__s32 status;
	__u32 pad;
};

/* A nonempty batch processes operations in order in one address space. */
struct gflux_pte_batch {
	__u64 ops;
	__u32 count;
	__u32 aspace_id;
};

_Static_assert(sizeof(struct gflux_pte_op) == 48, "gflux_pte_op size");
_Static_assert(sizeof(struct gflux_pte_batch) == 16, "gflux_pte_batch size");
_Static_assert(sizeof(struct gflux_vmalloc_map) == 24, "gflux_vmalloc_map size");

#endif
