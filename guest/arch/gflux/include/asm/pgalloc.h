/* SPDX-License-Identifier: GPL-2.0 */
/* Instance PAGE_TABLE reserve; no table is allocated or freed through buddy. */
#ifndef _ASM_GFLUX_PGALLOC_H
#define _ASM_GFLUX_PGALLOC_H

#include <linux/mm.h>

#ifndef CONFIG_GFLUX_HOST_LINUX
#include <asm/aspace.h>
#include <asm/ptpool.h>
#include <asm/return.h>
#endif

#ifdef CONFIG_GFLUX_HOST_LINUX
#include <asm-generic/pgalloc.h>
#else
static inline void pgd_free(struct mm_struct *mm, pgd_t *pgd)
{
	gflux_aspace_release(mm);
	gflux_return_free_tables(mm);
	gflux_pt_free(pgd);
}

static inline pte_t *pte_alloc_one_kernel(struct mm_struct *mm)
{
	return gflux_pt_alloc_reclaim(mm, 1);
}
static inline void pte_free_kernel(struct mm_struct *mm, pte_t *pte)
{
	gflux_pt_free(pte);
}
static inline pgtable_t pte_alloc_one(struct mm_struct *mm)
{
	void *table = gflux_pt_alloc_reclaim(mm, 1);

	if (!table)
		return NULL;
	if (!pagetable_pte_ctor(mm, virt_to_ptdesc(table))) {
		gflux_pt_free(table);
		return NULL;
	}
	return virt_to_page(table);
}
static inline void pte_free(struct mm_struct *mm, struct page *page)
{
	pagetable_dtor(page_ptdesc(page));
	gflux_pt_free(page_address(page));
}
static inline pmd_t *pmd_alloc_one(struct mm_struct *mm, unsigned long addr)
{
	void *table = gflux_pt_alloc_reclaim(mm, 2);

	if (!table)
		return NULL;
	if (!pagetable_pmd_ctor(mm, virt_to_ptdesc(table))) {
		gflux_pt_free(table);
		return NULL;
	}
	return table;
}
static inline void pmd_free(struct mm_struct *mm, pmd_t *pmd)
{
	pagetable_dtor(virt_to_ptdesc(pmd));
	gflux_pt_free(pmd);
}
static inline pud_t *pud_alloc_one(struct mm_struct *mm, unsigned long addr)
{
	return gflux_pt_alloc_reclaim(mm, 3);
}
static inline void pud_free(struct mm_struct *mm, pud_t *pud)
{
	gflux_pt_free(pud);
}
#endif
#define p4d_populate(mm, p4d, pud) \
	set_p4d(p4d, __p4d(_PAGE_TABLE + (unsigned long)__pa(pud)))

#ifdef CONFIG_GFLUX_HOST_LINUX
#define pmd_populate_kernel(mm, pmd, pte) \
	set_pmd(pmd, __pmd(_PAGE_TABLE + (unsigned long)__pa(pte)))

#define pmd_populate(mm, pmd, pte)                                             \
	set_pmd(pmd, __pmd(_PAGE_TABLE + ((unsigned long long)page_to_pfn(pte) \
					  << (unsigned long long)PAGE_SHIFT)))

/* Provided by arch/gflux/host/linux/mm/mmu.c. */
extern pgd_t *pgd_alloc(struct mm_struct *mm);

#define __pte_free_tlb(tlb, pte, address)                          \
	do {                                                       \
		tlb_remove_ptdesc((tlb), page_ptdesc(pte)); \
	} while (0)

/* P4D is folded; PUD, PMD and PTE are real allocated levels. */
#define __pud_free_tlb(tlb, pud, address) pud_free((tlb)->mm, pud)

#define __pmd_free_tlb(tlb, pmd, address)                           \
	do {                                                        \
		tlb_remove_ptdesc((tlb), virt_to_ptdesc(pmd)); \
	} while (0)
#else
static inline void gflux_pmd_populate(pmd_t *pmd, unsigned long physical)
{
	unsigned long entry = physical | _PAGE_TABLE;

	/* THP splitting constructs a stack PMD before publishing the PTE page.
	 * That temporary value owns no hardware link; do not read its potentially
	 * uninitialized contents or register it in the instance's table metadata.
	 */
	if (gflux_pt_frame(__pa(pmd)))
		set_pmd(pmd, __pmd(entry));
	else
		WRITE_ONCE(*pmd, __pmd(entry));
}

#define pmd_populate_kernel(mm, pmd, pte) \
	gflux_pmd_populate(pmd, __pa(pte))

#define pmd_populate(mm, pmd, pte) \
	gflux_pmd_populate(pmd, page_to_pfn(pte) << PAGE_SHIFT)

/* Provided by arch/gflux/host/uos/mm/mmu.c. */
extern pgd_t *pgd_alloc(struct mm_struct *);

#define __pte_free_tlb(tlb, pte, address) tlb_remove_table(tlb, page_address(pte))

/* P4D is folded; PUD, PMD and PTE are real allocated levels. */
#define __pud_free_tlb(tlb, pud, address) tlb_remove_table((tlb), pud)

#define __pmd_free_tlb(tlb, pmd, address) tlb_remove_table(tlb, pmd)
#endif

#endif /* _ASM_GFLUX_PGALLOC_H */
