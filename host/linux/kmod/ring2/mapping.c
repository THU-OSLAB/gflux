// SPDX-License-Identifier: GPL-2.0
/* Construct the guest's high half from an empty root. No host directory
 * is imported: the only common mappings are the pages used during entry.
 */
#include <linux/mem_encrypt.h>
#include <linux/mm.h>
#include <asm/cpu_entry_area.h>
#include <asm/pgtable.h>

#include "mm.h"
#include "switcher.h"

extern char gflux_entry_start[], gflux_entry_end[];
extern char gflux_switcher_stubs[], gflux_stubs_end[];
extern unsigned long gflux_ist_cr3[NR_CPUS];

static int entry_page(struct gflux_mm_ctx *ctx, unsigned long va,
		      unsigned long pa, pgprot_t prot)
{
	unsigned long *table = (unsigned long *)ctx->guest->root;
	int shift;

	for (shift = PGDIR_SHIFT; shift > PAGE_SHIFT; shift -= 9) {
		unsigned long *link = &table[(va >> shift) & (PTRS_PER_PTE - 1)];

		if (!*link) {
			struct page *page = alloc_page(GFP_KERNEL | __GFP_ZERO);

			if (!page)
				return -ENOMEM;
			list_add(&page->lru, &ctx->entry_tables);
			smp_store_release(link, __pa(page_address(page)) | _KERNPG_TABLE);
		}
		table = __va(__sme_clr(*link & PTE_PFN_MASK));
	}
	set_pte((pte_t *)&table[pte_index(va)],
		pfn_pte(pa >> PAGE_SHIFT, __pgprot(pgprot_val(prot) & ~_PAGE_GLOBAL)));
	return 0;
}

static int entry_range(struct gflux_mm_ctx *ctx, void *start, size_t len, pgprot_t prot)
{
	unsigned long va, end = (unsigned long)start + len;
	int err;

	for (va = (unsigned long)start & PAGE_MASK; va < end; va += PAGE_SIZE) {
		err = entry_page(ctx, va, slow_virt_to_phys((void *)va), prot);
		if (err)
			return err;
	}
	return 0;
}

static int entry_cpu(struct gflux_mm_ctx *ctx, int cpu)
{
	struct cpu_entry_area *cea = get_cpu_entry_area(cpu);
	struct gflux_switcher_cpu *sw = per_cpu_ptr(&gflux_switcher_cpu, cpu);
	unsigned long va;
	int err;

	err = entry_range(ctx, sw, PAGE_SIZE, PAGE_KERNEL_RO);
	if (!err)
		err = entry_range(ctx, &sw->scratch, PAGE_SIZE, PAGE_KERNEL);
	if (!err)
		err = entry_range(ctx, &cea->gdt, sizeof(cea->gdt), PAGE_KERNEL_RO);
	if (!err)
		err = entry_range(ctx, &cea->tss, sizeof(cea->tss), PAGE_KERNEL_RO);
	if (!err)
		err = entry_range(ctx, &cea->entry_stack_page, PAGE_SIZE, PAGE_KERNEL);
	if (err)
		return err;

	/* The IST stacks have unmapped guard pages and optional VC stacks. */
	for (va = (unsigned long)&cea->estacks; va < (unsigned long)(&cea->estacks + 1);
	     va += PAGE_SIZE) {
		unsigned int level;
		pte_t *pte = lookup_address(va, &level);

		if (!pte || !pte_present(*pte))
			continue;
		err = entry_range(ctx, (void *)va, PAGE_SIZE, PAGE_KERNEL);
		if (err)
			return err;
	}
	return 0;
}

int gflux_entry_map(struct gflux_mm_ctx *ctx)
{
	int cpu, err;

	err = entry_page(ctx, CPU_ENTRY_AREA_RO_IDT, slow_virt_to_phys(gflux_switcher_idt),
			 PAGE_KERNEL_RO);
	if (!err)
		err = entry_range(ctx, gflux_entry_start, gflux_entry_end - gflux_entry_start,
				  PAGE_KERNEL_ROX);
	if (!err)
		err = entry_range(ctx, gflux_switcher_stubs, gflux_stubs_end - gflux_switcher_stubs,
				  PAGE_KERNEL_ROX);
	if (!err)
		err = entry_range(ctx, gflux_ist_cr3, sizeof(gflux_ist_cr3), PAGE_KERNEL_RO);
	if (err)
		return err;
	for_each_possible_cpu(cpu) {
		err = entry_cpu(ctx, cpu);
		if (err)
			return err;
	}
	return 0;
}

/* Registration pins the state page for this instance. A new direct-map
 * PGD slot must also reach any application roots already constructed.
 */
int gflux_entry_map_state(struct gflux_mm_ctx *ctx, struct page *page)
{
	unsigned long va = (unsigned long)page_address(page), index;
	unsigned int slot = pgd_index(va);
	struct gflux_aspace *aspace;
	int err;

	mutex_lock(&ctx->entry_lock);
	err = entry_page(ctx, va, __pa(page_address(page)), PAGE_KERNEL);
	if (!err) {
		xa_lock(&ctx->aspaces);
		xa_for_each(&ctx->aspaces, index, aspace)
			set_pgd(&aspace->root[slot], ctx->guest->root[slot]);
		xa_unlock(&ctx->aspaces);
	}
	mutex_unlock(&ctx->entry_lock);
	return err;
}

void gflux_entry_unmap(struct gflux_mm_ctx *ctx)
{
	struct page *page, *next;

	list_for_each_entry_safe(page, next, &ctx->entry_tables, lru) {
		list_del(&page->lru);
		__free_page(page);
	}
}
