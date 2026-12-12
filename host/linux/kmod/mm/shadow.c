// SPDX-License-Identifier: GPL-2.0
/*
 * Shadow page tables: the user half of an application root, built and walked
 * by the module. Application writers hold the owning aspace's lock.
 * Supervisor faults install directory pages atomically before taking the
 * leaf lock. Tables are only added until the root is freed.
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

#ifndef CONFIG_RING2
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

static void shadow_free(unsigned long *table, unsigned int level, unsigned int nr)
{
	unsigned int i;

	for (i = 0; i < nr; i++) {
		unsigned long *child;

		if (!shadow_owns(table[i], level))
			continue;
		child = shadow_child(table[i]);
		if (level > 1) {
			shadow_free(child, level - 1, PTRS_PER_PTE);
		} else {
			if (virt_to_page(child)->private)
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

	/* A supervisor fault can sleep. Allocate only the missing table,
	 * without a reverse map: these leaves are indexed by host VA.
	 */
	if (!reserve) {
		unsigned long old;

		table = (void *)get_zeroed_page(GFP_KERNEL);
		if (!table)
			return NULL;
		virt_to_page(table)->private = 0;
		old = cmpxchg(slot, 0UL, __pa(table) | _PAGE_TABLE);
		if (old) {
			free_page((unsigned long)table);
			table = shadow_child(old);
		}
		return table;
	}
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

/* Descend to a PTE table or to the directory containing a shared link. */
static unsigned long *shadow_descend(pgd_t *root, unsigned long va, unsigned int stop,
				      struct gflux_shadow_reserve *reserve)
{
	unsigned long *table = (unsigned long *)root;
	unsigned int level;

	for (level = shadow_levels(); level > stop; level--) {
		unsigned long *slot = &table[(va >> shadow_shift(level)) & (PTRS_PER_PTE - 1)];
		unsigned long entry = smp_load_acquire(slot);

		table = entry ? shadow_child(entry) : shadow_link(slot, level, va, reserve);
		if (!table)
			return NULL;
	}
	return table;
}

struct gflux_shadow_slot *gflux_shadow_slot(pgd_t *root, unsigned long va,
					    struct gflux_shadow_reserve *reserve)
{
	unsigned long *table = shadow_descend(root, va, 0, reserve);

	if (!table)
		return NULL;
	return &((struct gflux_shadow_meta *)virt_to_page(table)->private)->slot[pte_index(va)];
}

#ifdef CONFIG_RING2
pte_t *gflux_shadow_guest_pte(pgd_t *root, unsigned long va)
{
	pte_t *table = (pte_t *)shadow_descend(root, va, 0, NULL);

	return table ? table + pte_index(va) : NULL;
}

/* The application borrows existing guest P4D links. No leaves are
 * populated here. Guest directories are published once and never removed
 * during the instance's lifetime. The caller holds the application lock.
 */
bool gflux_shadow_share(pgd_t *root, pgd_t *guest, unsigned long start, unsigned long end,
			struct gflux_shadow_reserve *reserve)
{
	unsigned long va;

	for (va = start & P4D_MASK; va < end; va += P4D_SIZE) {
		unsigned long index = (va >> P4D_SHIFT) & (PTRS_PER_PTE - 1);
		pgd_t *top = pgd_offset_pgd(guest, va);
		unsigned long *table, entry;

		if (pgd_none(READ_ONCE(*top)))
			continue;
		entry = p4d_val(READ_ONCE(*p4d_offset(top, va)));
		if (!entry)
			continue;
		table = shadow_descend(root, va, SHADOW_P4D_LEVEL, reserve);
		if (!table)
			return false;
		if (!table[index])
			smp_store_release(&table[index], entry & ~_PAGE_USER);
	}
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
		unsigned long entry = READ_ONCE(table[i]), lo = base + (i << shift);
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
