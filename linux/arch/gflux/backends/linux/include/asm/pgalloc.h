/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Flux page-table allocation, derived from arch/um/include/asm/pgalloc.h.
 * lower-level allocators come from asm-generic; mmu.c provides pgd_alloc.
 */
#ifndef _ASM_FLUX_PGALLOC_H
#define _ASM_FLUX_PGALLOC_H

#include <linux/mm.h>

#ifdef CONFIG_GFLUX_UPF_MM
#include <asm/upf.h>

extern pgd_t *pgd_alloc(struct mm_struct *mm);
extern void pgd_free(struct mm_struct *mm, pgd_t *pgd);

static inline pmd_t *pmd_alloc_one(struct mm_struct *mm, unsigned long address)
{
	struct page *page = flux_upf_alloc_table(mm, address & PGDIR_MASK,
						 FLUX_UPF_TABLE_LEVEL_PMD);

	return page ? page_address(page) : NULL;
}

static inline struct page *pte_alloc_one(struct mm_struct *mm)
{
	return flux_upf_alloc_table(mm, 0, FLUX_UPF_TABLE_LEVEL_PTE);
}

static inline pte_t *pte_alloc_one_kernel(struct mm_struct *mm)
{
	struct page *page = pte_alloc_one(mm);

	return page ? page_address(page) : NULL;
}

#define pmd_populate(mm, p, v) \
	flux_upf_populate((unsigned long *)(p), page_address(v))
#define pmd_populate_kernel(mm, p, v) \
	flux_upf_populate((unsigned long *)(p), (v))

static inline void pmd_free(struct mm_struct *mm, pmd_t *p)
{
	flux_upf_free_table(virt_to_page(p), FLUX_UPF_TABLE_LEVEL_PMD);
}

static inline void pte_free(struct mm_struct *mm, struct page *page)
{
	flux_upf_free_table(page, FLUX_UPF_TABLE_LEVEL_PTE);
}

static inline void pte_free_kernel(struct mm_struct *mm, pte_t *p)
{
	pte_free(mm, virt_to_page(p));
}

#define __pte_free_tlb(tlb, p, a)                                 \
	do {                                                      \
		flux_upf_table_dtor(p, FLUX_UPF_TABLE_LEVEL_PTE); \
		tlb_remove_page_ptdesc(tlb, page_ptdesc(p));      \
	} while (0)
#define __pmd_free_tlb(tlb, p, a)                               \
	do {                                                    \
		flux_upf_table_dtor(virt_to_page(p),            \
				    FLUX_UPF_TABLE_LEVEL_PMD);  \
		tlb_remove_page_ptdesc(tlb, virt_to_ptdesc(p)); \
	} while (0)
#define __pud_free_tlb(tlb, p, a) \
	do {                      \
	} while (0)
#else

#include <asm-generic/pgalloc.h>

#define p4d_populate(mm, p4d, pud) \
	set_p4d(p4d, __p4d(_PAGE_TABLE + (unsigned long)__pa(pud)))

#define pmd_populate_kernel(mm, pmd, pte) \
	set_pmd(pmd, __pmd(_PAGE_TABLE + (unsigned long)__pa(pte)))

#define pmd_populate(mm, pmd, pte)                                             \
	set_pmd(pmd, __pmd(_PAGE_TABLE + ((unsigned long long)page_to_pfn(pte) \
					  << (unsigned long long)PAGE_SHIFT)))

/* Provided by arch/gflux/backends/linux/mm/mmu.c. */
extern pgd_t *pgd_alloc(struct mm_struct *mm);

#define __pte_free_tlb(tlb, pte, address)                          \
	do {                                                       \
		pagetable_pte_dtor(page_ptdesc(pte));              \
		tlb_remove_page_ptdesc((tlb), (page_ptdesc(pte))); \
	} while (0)

/* P4D is folded; PUD, PMD and PTE are real allocated levels. */
#define __pud_free_tlb(tlb, pud, address) pud_free((tlb)->mm, pud)

#define __pmd_free_tlb(tlb, pmd, address)                           \
	do {                                                        \
		pagetable_pmd_dtor(virt_to_ptdesc(pmd));            \
		tlb_remove_page_ptdesc((tlb), virt_to_ptdesc(pmd)); \
	} while (0)

#endif /* CONFIG_GFLUX_UPF_MM */
#endif /* _ASM_FLUX_PGALLOC_H */
