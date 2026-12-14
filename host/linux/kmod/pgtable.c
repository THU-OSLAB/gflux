// SPDX-License-Identifier: GPL-2.0
/*
 * Shadow page tables: the user half of an application root, built and walked
 * by the module. Directory installation is serialized by root_lock.
 * Leaf locks are taken only after the directory becomes visible.
 */
#include <linux/mem_encrypt.h>
#include <linux/mm.h>
#include "pgtable.h"
#include "mm.h"
#include "entry/idt.h"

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

	if (root)
		gflux_map_kernel_half(root);
	return root;
}

/* All vCPUs have dropped this root. Free its directory pages directly. */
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
	if (level == 1) {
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
				      gfp_t gfp)
{
	unsigned long *table = (unsigned long *)aspace->root;
	unsigned int level;

	for (level = shadow_levels(); level > 0; level--) {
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
	unsigned long *table = shadow_descend(aspace, va, gfp);

	if (!table)
		return NULL;
	return &((struct gflux_shadow_meta *)virt_to_page(table)->private)->slot[pte_index(va)];
}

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

		if (!entry)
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
