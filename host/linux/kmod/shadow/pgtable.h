/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _GFLUX_SHADOW_PGTABLE_H
#define _GFLUX_SHADOW_PGTABLE_H

#include <linux/pgtable.h>

struct gflux_aspace;
extern pgd_t *gflux_kernel_pgd;

/*
 * Shadow tables cover the low half. Only an application PTE table needs
 * a metadata block: for each PTE slot, the guest RAM page it translates and
 * its links in the reverse map chain of that page (see aspace.c).
 */
struct gflux_shadow_slot {
	struct gflux_shadow_slot *next;
	struct gflux_shadow_slot *prev;
	unsigned long ram;
};

struct gflux_shadow_meta {
	pte_t *ptes;
	/* Application VA of slot 0. */
	unsigned long va;
	/* Index only populated application leaves. These fields fit in
	 * the metadata allocation already required by the reverse map.
	 */
	struct list_head mapped;
	unsigned int nr_present;
	DECLARE_BITMAP(present, PTRS_PER_PTE);
	struct gflux_shadow_slot slot[PTRS_PER_PTE];
};

/* Aligned to its size, so a slot finds its block by masking its address. */
#define GFLUX_SHADOW_META_ORDER 2
#define GFLUX_SHADOW_META_SIZE (PAGE_SIZE << GFLUX_SHADOW_META_ORDER)

static inline struct gflux_shadow_meta *gflux_shadow_slot_meta(struct gflux_shadow_slot *slot)
{
	return (void *)((unsigned long)slot & ~(GFLUX_SHADOW_META_SIZE - 1));
}

static inline pte_t *gflux_shadow_slot_pte(struct gflux_shadow_slot *slot)
{
	struct gflux_shadow_meta *meta = gflux_shadow_slot_meta(slot);

	return &meta->ptes[slot - meta->slot];
}

static inline unsigned long gflux_shadow_slot_va(struct gflux_shadow_slot *slot)
{
	struct gflux_shadow_meta *meta = gflux_shadow_slot_meta(slot);

	return meta->va + ((slot - meta->slot) << PAGE_SHIFT);
}

pgd_t *gflux_shadow_alloc_root(void);
void gflux_shadow_free_root(struct gflux_aspace *aspace);
/* Prepare the directory before locking the leaf and checking its epoch. */
struct gflux_shadow_slot *gflux_shadow_slot(struct gflux_aspace *aspace,
					    unsigned long va, gfp_t gfp);
#ifdef CONFIG_RING2
pte_t *gflux_shadow_guest_pte(struct gflux_aspace *aspace, unsigned long va);
bool gflux_shadow_share(struct gflux_aspace *aspace, pgd_t *guest,
			unsigned long start, unsigned long end);
#endif
void gflux_shadow_walk(pgd_t *root, unsigned long start, unsigned long end,
		       void (*fn)(pte_t *, unsigned long, unsigned long, void *),
		       void *arg);

#endif
