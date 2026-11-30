// SPDX-License-Identifier: GPL-2.0
/*
 * Shadow page tables: the user half of an application root, built and walked
 * by the module. Callers serialize changes with the owning aspace's lock;
 * tables are only added until the root is freed.
 */
#include <linux/mem_encrypt.h>
#include <linux/mm.h>
#include "shadow.h"
#include "../switcher.h"
#include "../symbols.h"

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

	/* Like pgd_alloc(), share the host kernel's tables. The x86-64 kernel
	 * preallocates the vmalloc top-level slots at boot; changes below them
	 * are visible through both roots. Host memory hot-add into an unused
	 * kernel PGD slot is outside the supported host configuration.
	 */
	if (root) {
		clone_pgd_range(root + PTRS_PER_PGD / 2,
				gflux_kernel_pgd + PTRS_PER_PGD / 2, PTRS_PER_PGD / 2);
		gflux_switcher_aspace_init(root);
	}
	return root;
}

static void shadow_free(unsigned long *table, unsigned int level, unsigned int nr)
{
	unsigned int i;

	for (i = 0; i < nr; i++) {
		unsigned long *child;

		if (!table[i])
			continue;
		child = shadow_child(table[i]);
		if (level > 1) {
			shadow_free(child, level - 1, PTRS_PER_PTE);
		} else {
			free_pages(virt_to_page(child)->private, GFLUX_SHADOW_META_ORDER);
			free_page((unsigned long)child);
		}
	}
	free_page((unsigned long)table);
}

void gflux_shadow_free_root(pgd_t *root)
{
	shadow_free((unsigned long *)root, shadow_levels(), PTRS_PER_PGD / 2);
}

void gflux_shadow_reserve_fill(struct gflux_shadow_reserve *reserve)
{
	while (reserve->tables_nr < GFLUX_SHADOW_RESERVE_TABLES) {
		void *table = (void *)get_zeroed_page(GFP_KERNEL);

		if (!table)
			return;
		reserve->tables[reserve->tables_nr++] = table;
	}
	while (reserve->metas_nr < GFLUX_SHADOW_RESERVE_METAS) {
		/* Slots are initialized when their PTE is first published. */
		void *meta = (void *)__get_free_pages(GFP_KERNEL, GFLUX_SHADOW_META_ORDER);

		if (!meta)
			return;
		reserve->metas[reserve->metas_nr++] = meta;
	}
}

void gflux_shadow_reserve_free(struct gflux_shadow_reserve *reserve)
{
	while (reserve->tables_nr)
		free_page((unsigned long)reserve->tables[--reserve->tables_nr]);
	while (reserve->metas_nr)
		free_pages((unsigned long)reserve->metas[--reserve->metas_nr],
			   GFLUX_SHADOW_META_ORDER);
}

/*
 * Link a new table below slot from the reserve. A PTE table also takes its
 * metadata block, recorded in the table's struct page.
 */
static unsigned long *shadow_link(unsigned long *slot, unsigned int level,
				  unsigned long va, struct gflux_shadow_reserve *reserve)
{
	unsigned long *table;

	if (!reserve->tables_nr || (level == 1 && !reserve->metas_nr))
		return NULL;
	table = reserve->tables[--reserve->tables_nr];
	if (level == 1) {
		struct gflux_shadow_meta *meta = reserve->metas[--reserve->metas_nr];

		meta->ptes = (pte_t *)table;
		meta->va = va & PMD_MASK;
		virt_to_page(table)->private = (unsigned long)meta;
	}
	smp_store_release(slot, __pa(table) | _PAGE_TABLE);
	return table;
}

/* The slot for va, adding missing tables from reserve; NULL if it ran out. */
struct gflux_shadow_slot *gflux_shadow_slot(pgd_t *root, unsigned long va,
					    struct gflux_shadow_reserve *reserve)
{
	unsigned long *table = (unsigned long *)root;
	unsigned int level;

	for (level = shadow_levels(); level; level--) {
		unsigned long *slot = &table[(va >> shadow_shift(level)) & (PTRS_PER_PTE - 1)];

		table = *slot ? shadow_child(*slot) : shadow_link(slot, level, va, reserve);
		if (!table)
			return NULL;
	}
	return &((struct gflux_shadow_meta *)virt_to_page(table)->private)->slot[pte_index(va)];
}

static void shadow_walk(unsigned long *table, unsigned int level, unsigned long base,
			unsigned long start, unsigned long end,
			void (*fn)(struct gflux_shadow_meta *, unsigned long, unsigned long, void *),
			void *arg)
{
	unsigned int shift = shadow_shift(level);
	unsigned long i;

	for (i = (start - base) >> shift; i < PTRS_PER_PTE && base + (i << shift) < end; i++) {
		unsigned long entry = READ_ONCE(table[i]), lo = base + (i << shift);
		unsigned long *child;

		if (!entry)
			continue;
		child = shadow_child(entry);
		if (level > 1)
			shadow_walk(child, level - 1, lo, max(start, lo), end, fn, arg);
		else
			fn((struct gflux_shadow_meta *)virt_to_page(child)->private,
			   max(start, lo), min(end, lo + PMD_SIZE), arg);
	}
}

/*
 * Call fn for each PTE table that exists in [start, end), with the part of
 * the range it covers. Tables are only added until the root is freed, so the
 * walk needs no lock.
 */
void gflux_shadow_walk(pgd_t *root, unsigned long start, unsigned long end,
		       void (*fn)(struct gflux_shadow_meta *, unsigned long, unsigned long, void *),
		       void *arg)
{
	shadow_walk((unsigned long *)root, shadow_levels(), 0, start, end, fn, arg);
}
