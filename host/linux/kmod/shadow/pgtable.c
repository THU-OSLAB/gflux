// SPDX-License-Identifier: GPL-2.0
/*
 * Shadow page tables: the user half of an application root, built and walked
 * by the module. Directory installation is serialized by root_lock.
 * Leaf locks are taken only after the directory becomes visible.
 */
#include <linux/mem_encrypt.h>
#include <linux/mm.h>
#include "pgtable.h"
#include "switcher.h"

static_assert(sizeof(struct gflux_shadow_meta) <= GFLUX_SHADOW_META_SIZE);

/* Levels above the PTE tables; four-level paging folds P4D. */
static unsigned int shadow_levels(void)
{
	return pgtable_l5_enabled() ? 4 : 3;
}

static unsigned int shadow_shift(unsigned int level)
{
	return PAGE_SHIFT + level * 9;
}

static unsigned long *shadow_child(unsigned long entry)
{
	return __va(__sme_clr(entry & PTE_PFN_MASK));
}

pgd_t *gflux_shadow_alloc_root(void)
{
	pgd_t *root = (pgd_t *)get_zeroed_page(GFP_KERNEL);

#ifndef CONFIG_RING2
	if (root)
		gflux_ring3_map_root(root);
#endif
	return root;
}

enum { SHADOW_P4D_LEVEL = (P4D_SHIFT - PAGE_SHIFT) / 9 };

/* Each private root borrows supervisor-only P4D links from the guest.
 * The owner keeps ordinary table links, with U/S cleared at the leaves.
 */
static bool shadow_owns(unsigned long entry, unsigned int level)
{
	return entry && (!IS_ENABLED(CONFIG_RING2) || level != SHADOW_P4D_LEVEL ||
			 (entry & _PAGE_USER));
}

/* All vCPUs have dropped this root. Free its own table pages without
 * walking empty directories or following shared supervisor links.
 */
void gflux_shadow_free_root(struct gflux_aspace *aspace)
{
	struct page *page, *next;

	list_for_each_entry_safe(page, next, &aspace->table_pages, lru) {
		if (page->private) {
			free_pages(page->private, GFLUX_SHADOW_META_ORDER);
			page->private = 0;
		}
		__free_page(page);
	}
	free_page((unsigned long)aspace->root);
}

/* Allocate only the missing level. RUN may neither reclaim nor wait on
 * root_lock. A failed attempt is retried from the sleepable ioctl.
 */
static unsigned long *shadow_link(struct gflux_aspace *aspace, unsigned long *slot,
				  unsigned int level, unsigned long va, gfp_t gfp)
{
	struct gflux_shadow_meta *meta = NULL;
	unsigned long *table, *child = NULL;

	table = (void *)get_zeroed_page(gfp);
	if (!table)
		return NULL;
	if (level == 1 && aspace->key) {
		meta = (void *)__get_free_pages(gfp, GFLUX_SHADOW_META_ORDER);
		if (!meta)
			goto free_table;
		meta->ptes = (pte_t *)table;
		meta->va = va & PMD_MASK;
		meta->nr_present = 0;
		bitmap_zero(meta->present, PTRS_PER_PTE);
	}

	if (gfpflags_allow_blocking(gfp))
		spin_lock(&aspace->root_lock);
	else if (!spin_trylock(&aspace->root_lock))
		goto free_table;
	if (!*slot) {
		virt_to_page(table)->private = (unsigned long)meta;
		list_add(&virt_to_page(table)->lru, &aspace->table_pages);
		smp_store_release(slot, __pa(table) | _PAGE_TABLE);
		spin_unlock(&aspace->root_lock);
		return table;
	}
	/* Another publisher installed this directory during allocation. */
	child = shadow_child(*slot);
	spin_unlock(&aspace->root_lock);
free_table:
	free_pages((unsigned long)meta, GFLUX_SHADOW_META_ORDER);
	free_page((unsigned long)table);
	return child;
}

/* Directories are installed once and live until the last root put. */
static unsigned long *shadow_descend(struct gflux_aspace *aspace, unsigned long va,
				      unsigned int stop, gfp_t gfp)
{
	unsigned long *table = (unsigned long *)aspace->root;
	unsigned int level;

	for (level = shadow_levels(); level > stop; level--) {
		unsigned long *slot = &table[(va >> shadow_shift(level)) & (PTRS_PER_PTE - 1)];
		unsigned long entry = smp_load_acquire(slot);

		table = entry ? shadow_child(entry) : shadow_link(aspace, slot, level, va, gfp);
		if (!table)
			return NULL;
	}
	return table;
}

struct gflux_shadow_slot *gflux_shadow_slot(struct gflux_aspace *aspace,
					    unsigned long va, gfp_t gfp)
{
	unsigned long *table = shadow_descend(aspace, va, 0, gfp);

	if (!table)
		return NULL;
	return &((struct gflux_shadow_meta *)virt_to_page(table)->private)->slot[pte_index(va)];
}

#ifdef CONFIG_RING2
pte_t *gflux_shadow_guest_pte(struct gflux_aspace *aspace, unsigned long va)
{
	pte_t *table = (pte_t *)shadow_descend(aspace, va, 0, GFP_KERNEL);

	return table ? table + pte_index(va) : NULL;
}

/* All guest windows lie within the first 256 TiB. Their P4D links
 * occupy a single directory, including on five-level hosts. Holding
 * root_lock here also orders a new BIND against a PKS local revoke.
 */
bool gflux_shadow_share(struct gflux_aspace *aspace, pgd_t *guest,
			unsigned long start, unsigned long end)
{
	unsigned long *table, va;

	table = shadow_descend(aspace, start, SHADOW_P4D_LEVEL, GFP_KERNEL);
	if (!table)
		return false;
	spin_lock(&aspace->root_lock);
	for (va = start & P4D_MASK; va < end; va += P4D_SIZE) {
		unsigned long index = (va >> P4D_SHIFT) & (PTRS_PER_PTE - 1);
		pgd_t *top = pgd_offset_pgd(guest, va);
		unsigned long entry;

		if (table[index] || pgd_none(smp_load_acquire(top)))
			continue;
		entry = p4d_val(smp_load_acquire(p4d_offset(top, va)));
		if (entry)
			smp_store_release(&table[index], entry & ~_PAGE_USER);
	}
	spin_unlock(&aspace->root_lock);
	return true;
}
#endif

static void shadow_walk(unsigned long *table, unsigned int level, unsigned long base,
			unsigned long start, unsigned long end,
			void (*fn)(pte_t *, unsigned long, unsigned long, void *),
			void *arg)
{
	unsigned int shift = shadow_shift(level);
	unsigned long i;

	for (i = (start - base) >> shift; i < PTRS_PER_PTE && base + (i << shift) < end; i++) {
		unsigned long entry = smp_load_acquire(&table[i]), lo = base + (i << shift);
		unsigned long *child;

		if (!shadow_owns(entry, level))
			continue;
		child = shadow_child(entry);
		if (level > 1)
			shadow_walk(child, level - 1, lo, max(start, lo), end, fn, arg);
		else
			fn((pte_t *)child, max(start, lo), min(end, lo + PMD_SIZE), arg);
	}
}

/*
 * Call fn for each PTE table that exists in [start, end), with the part of
 * the range it covers. Tables are only added until the root is freed, so the
 * walk needs no lock.
 */
void gflux_shadow_walk(pgd_t *root, unsigned long start, unsigned long end,
		       void (*fn)(pte_t *, unsigned long, unsigned long, void *),
		       void *arg)
{
	shadow_walk((unsigned long *)root, shadow_levels(), 0, start, end, fn, arg);
}
