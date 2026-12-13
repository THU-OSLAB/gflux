// SPDX-License-Identifier: GPL-2.0
/* The upper half belongs to the instance. Only private pages go on
 * entry_pages; application roots borrow the resulting PGD entries.
 */
#include <linux/mem_encrypt.h>
#include <linux/mm.h>
#include <linux/slab.h>
#include <asm/cpu_entry_area.h>
#include <asm/pgtable.h>

#include "mm.h"
#include "switcher.h"
#include "pks.h"

extern char gflux_entry_start[], gflux_entry_end[];
extern char gflux_switcher_stubs[], gflux_stubs_end[];
extern unsigned long gflux_ist_cr3[NR_CPUS];

/* Copy only the path to an entry leaf. When a direct-map huge page
 * covers the requested address, preserve all sibling PFNs and attributes.
 */
static unsigned long *entry_child(struct gflux_mm_ctx *ctx, unsigned long *link,
				  unsigned long source, int shift)
{
	unsigned long *table;
	struct page *page;

	/* Hardware may update the accessed bit on either path. Compare
	 * directory PFNs, never the flags, to identify a borrowed table.
	 */
	if (*link && !(*link & _PAGE_PSE) && (!source || (source & _PAGE_PSE) ||
					      ((*link ^ source) & PTE_PFN_MASK)))
		return __va(__sme_clr(*link & PTE_PFN_MASK));
	page = alloc_page(GFP_KERNEL | __GFP_ZERO);
	if (!page)
		return NULL;
	list_add(&page->lru, &ctx->entry_pages);
	table = page_address(page);
	if (*link & _PAGE_PSE) {
		unsigned long base = *link;
		int i;

		if (shift == PMD_SHIFT) {
			base &= ~(_PAGE_PSE | _PAGE_PAT_LARGE);
			if (*link & _PAGE_PAT_LARGE)
				base |= _PAGE_PAT;
		}
		for (i = 0; i < PTRS_PER_PTE; i++)
			table[i] = base + ((unsigned long)i << (shift - 9));
	} else if (*link) {
		memcpy(table, __va(__sme_clr(*link & PTE_PFN_MASK)), PAGE_SIZE);
	}
	smp_store_release(link, __pa(table) | _KERNPG_TABLE);
	return table;
}

static pte_t *entry_pte(struct gflux_mm_ctx *ctx, unsigned long va)
{
	unsigned long *table = (unsigned long *)ctx->guest->root;
	unsigned long *host = IS_ENABLED(CONFIG_GFLUX_PKS) ? (void *)gflux_kernel_pgd : NULL;
	int shift;

	for (shift = PGDIR_SHIFT; shift > PAGE_SHIFT; shift -= 9) {
		unsigned int index = (va >> shift) & (PTRS_PER_PTE - 1);
		unsigned long source = host ? READ_ONCE(host[index]) : 0;

		table = entry_child(ctx, &table[index], source, shift);
		if (!table)
			return NULL;
		host = source && !(source & _PAGE_PSE) ?
			__va(__sme_clr(source & PTE_PFN_MASK)) : NULL;
	}
	return (pte_t *)&table[pte_index(va)];
}

int gflux_entry_page(struct gflux_mm_ctx *ctx, unsigned long va,
		     unsigned long pa, pgprot_t prot)
{
	unsigned long flags = pgprot_val(prot) & ~_PAGE_GLOBAL;
	pte_t *slot = entry_pte(ctx, va);
	pte_t pte;

	if (!slot)
		return -ENOMEM;
	pte = pfn_pte(pa >> PAGE_SHIFT, __pgprot(flags));
	/* pfn_pte masks pkeys if the host disabled user protection keys. */
	if (IS_ENABLED(CONFIG_GFLUX_PKS)) {
		unsigned long key = (flags & _PAGE_RW) && !(flags & GFLUX_KEY_SHARED_RO) ?
				    GFLUX_KEY_GUEST : GFLUX_KEY_SHARED_RO;

		pte = __pte(pte_val(pte) | key);
	}
	set_pte(slot, pte);
	return 0;
}

static int entry_range(struct gflux_mm_ctx *ctx, void *start, size_t len, pgprot_t prot)
{
	unsigned long va, end = (unsigned long)start + len;
	int err;

	for (va = (unsigned long)start & PAGE_MASK; va < end; va += PAGE_SIZE) {
		err = gflux_entry_page(ctx, va, slow_virt_to_phys((void *)va), prot);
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

	/* BIND updates the active slot in CPL0. WD2 and CR0.WP protect
	 * this page in CPL2; the isolated root keeps a read-only PTE.
	 */
	err = entry_range(ctx, sw, PAGE_SIZE, IS_ENABLED(CONFIG_GFLUX_PKS) ?
			  __pgprot(pgprot_val(PAGE_KERNEL) | GFLUX_KEY_SHARED_RO) : PAGE_KERNEL_RO);
	if (err)
		return err;
	ctx->state_ptes[cpu] = entry_pte(ctx, (unsigned long)sw->entry_page);
	if (!ctx->state_ptes[cpu])
		return -ENOMEM;
	set_pte(ctx->state_ptes[cpu], __pte(0));
	err = entry_range(ctx, &cea->gdt, sizeof(cea->gdt), PAGE_KERNEL_RO);
	if (IS_ENABLED(CONFIG_GFLUX_PKS))
		return err ?: gflux_pks_map_cpu(ctx, cpu);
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

	ctx->state_ptes = kcalloc(nr_cpu_ids, sizeof(*ctx->state_ptes), GFP_KERNEL);
	if (!ctx->state_ptes)
		return -ENOMEM;
	if (IS_ENABLED(CONFIG_GFLUX_PKS))
		clone_pgd_range(ctx->guest->root + PTRS_PER_PGD / 2,
				gflux_kernel_pgd + PTRS_PER_PGD / 2, PTRS_PER_PGD / 2);
	err = gflux_entry_page(ctx, CPU_ENTRY_AREA_RO_IDT, slow_virt_to_phys(gflux_switcher_idt),
			 PAGE_KERNEL_RO);
	if (!err && !IS_ENABLED(CONFIG_GFLUX_PKS)) {
		err = entry_range(ctx, gflux_entry_start, gflux_entry_end - gflux_entry_start,
				  PAGE_KERNEL_ROX);
		if (!err)
			err = entry_range(ctx, gflux_switcher_stubs,
					  gflux_stubs_end - gflux_switcher_stubs, PAGE_KERNEL_ROX);
		if (!err)
			err = entry_range(ctx, gflux_ist_cr3, sizeof(gflux_ist_cr3), PAGE_KERNEL_RO);
	}
	if (err)
		return err;
	for_each_possible_cpu(cpu) {
		err = entry_cpu(ctx, cpu);
		if (err)
			return err;
	}
	return 0;
}

/* Only this CPU uses its entry VA. All CPU-local root slots are
 * dropped on unload and the first load of each PCID flushes it.
 */
void gflux_entry_bind_state(struct gflux_vcpu *vcpu)
{
	pte_t pte = pfn_pte(page_to_pfn(vcpu->page), PAGE_KERNEL);

	lockdep_assert_irqs_disabled();
	pte = __pte(pte_val(pte) & ~_PAGE_GLOBAL);
	if (IS_ENABLED(CONFIG_GFLUX_PKS))
		pte = __pte(pte_val(pte) | GFLUX_KEY_GUEST);
	set_pte(vcpu->ctx->state_ptes[smp_processor_id()], pte);
}

void gflux_entry_unmap(struct gflux_mm_ctx *ctx)
{
	struct page *page, *next;

	kfree(ctx->state_ptes);
	list_for_each_entry_safe(page, next, &ctx->entry_pages, lru) {
		list_del(&page->lru);
		__free_page(page);
	}
}
