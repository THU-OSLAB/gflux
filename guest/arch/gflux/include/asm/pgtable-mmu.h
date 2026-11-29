/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Derived from arch/um/include/asm/pgtable.h
 */
#ifndef _ASM_GFLUX_PGTABLE_MMU_H
#define _ASM_GFLUX_PGTABLE_MMU_H

#include <asm/page.h>
#include <asm-generic/pgtable-nop4d.h>
#include <linux/mm_types.h>

/* PFN shift within a pte value (gflux stores phys addr in the high bits). */
#ifndef PFN_PTE_SHIFT
#define PFN_PTE_SHIFT	PAGE_SHIFT
#endif

#define FIRST_USER_ADDRESS 0UL

#define PGDIR_SHIFT 39
#define PGDIR_SIZE (1UL << PGDIR_SHIFT)
#define PGDIR_MASK (~(PGDIR_SIZE - 1))

#define PUD_SHIFT 30
#define PUD_SIZE (1UL << PUD_SHIFT)
#define PUD_MASK (~(PUD_SIZE - 1))

#define PMD_SHIFT 21
#define PMD_SIZE (1UL << PMD_SHIFT)
#define PMD_MASK (~(PMD_SIZE - 1))

/*
 * entries per page directory level
 */
#define PTRS_PER_PTE 512
#define PTRS_PER_PMD 512
#define PTRS_PER_PUD 512
#define PTRS_PER_PGD 512

#define pte_ERROR(e) \
		pr_err("%s:%d: bad pte %p(%016lx).\n", __FILE__, __LINE__, &(e), \
			pte_val(e))
#define pmd_ERROR(e) \
		pr_err("%s:%d: bad pmd %p(%016lx).\n", __FILE__, __LINE__, &(e), \
			pmd_val(e))
#define pud_ERROR(e) \
		pr_err("%s:%d: bad pud %p(%016lx).\n", __FILE__, __LINE__, &(e), \
			pud_val(e))
#define pgd_ERROR(e) \
		pr_err("%s:%d: bad pgd %p(%016lx).\n", __FILE__, __LINE__, &(e), \
			pgd_val(e))

#define pte_present(x)	pte_get_bits(x, (_PAGE_PRESENT | _PAGE_PROTNONE))

static inline pte_t __pte_next_pfn(pte_t pte)
{
	return __pte(pte_val(pte) + (1UL << PFN_PTE_SHIFT));
}

#define __HAVE_ARCH_PTE_SAME
static inline int pte_same(pte_t pte_a, pte_t pte_b)
{
	return pte_val(pte_a) == pte_val(pte_b);
}

/* P4D is folded into PGD; each entry points at a real PUD page. */
#define p4d_none(x) (!p4d_val(x))
#define p4d_present(x) (p4d_val(x) & _PAGE_PRESENT)
#define pud_none(x) (!pud_val(x))
#define pud_present(x) (pud_val(x) & _PAGE_PRESENT)
#define pud_populate(mm, pud, pmd) set_pud(pud, __pud(_PAGE_TABLE + __pa(pmd)))
#define pmd_none(x) (!pmd_val(x))

#define _PAGE_TABLE \
	(_PAGE_PRESENT | _PAGE_RW | _PAGE_USER | _PAGE_ACCESSED | _PAGE_DIRTY)
#define _KERNPG_TABLE (_PAGE_PRESENT | _PAGE_RW | _PAGE_ACCESSED | _PAGE_DIRTY)

#include <asm/host_pgtable.h>

#define p4d_page(p4d) phys_to_page(p4d_val(p4d) & GFLUX_PFN_MASK)
#define p4d_pgtable(p4d) ((pud_t *)__va(p4d_val(p4d) & GFLUX_PFN_MASK))
#define pud_page(pud) phys_to_page(pud_val(pud) & GFLUX_PFN_MASK)
#define pud_pgtable(pud) ((pmd_t *)__va(pud_val(pud) & GFLUX_PFN_MASK))
#define pmd_page(pmd) phys_to_page(pmd_val(pmd) & GFLUX_PFN_MASK)
#define pmd_page_vaddr(pmd) ((unsigned long)__va(pmd_val(pmd) & GFLUX_PFN_MASK))
#define pmd_pfn(pmd) ((pmd_val(pmd) & GFLUX_PFN_MASK) >> PAGE_SHIFT)

static inline unsigned long pte_pfn(pte_t pte)
{
	return phys_to_pfn(pte_val(pte) & GFLUX_PFN_MASK);
}

static inline pte_t pfn_pte(unsigned long page_nr, pgprot_t pgprot)
{
	pte_t pte;
	phys_t phys = pfn_to_phys(page_nr);

	pte_set_val(pte, phys, pgprot);
	return pte;
}

static inline pmd_t pfn_pmd(unsigned long page_nr, pgprot_t pgprot)
{
	return __pmd((page_nr << PAGE_SHIFT) | pgprot_val(pgprot));
}

static inline void p4d_clear(p4d_t *p4d)
{
	set_p4d(p4d, __p4d(0));
}

static inline void pud_clear(pud_t *pud)
{
	set_pud(pud, __pud(0));
}

extern pgd_t swapper_pg_dir[PTRS_PER_PGD];

extern unsigned long memory_end;

/*
 * ZERO_PAGE is a global shared page that is always zero: used
 * for zero-mapped memory areas etc..
 */
#define ZERO_PAGE(vaddr) virt_to_page(empty_zero_page)

#define pte_page(x) pfn_to_page(pte_pfn(x))

/*
 * =================================
 * Flags checking section.
 * =================================
 */

static inline int pte_none(pte_t pte)
{
	return pte_is_zero(pte);
}

/*
 * The following only work if pte_present() is true.
 * Undefined behaviour if not..
 */
static inline int pte_read(pte_t pte)
{
	return ((pte_get_bits(pte, _PAGE_USER)) &&
	       !(pte_get_bits(pte, _PAGE_PROTNONE)));
}

static inline int pte_exec(pte_t pte)
{
	return (pte_get_bits(pte, _PAGE_EXEC) &&
	       !(pte_get_bits(pte, _PAGE_PROTNONE)));
}

static inline int pte_write(pte_t pte)
{
	return ((pte_get_bits(pte, _PAGE_RW)) &&
	       !(pte_get_bits(pte, _PAGE_PROTNONE)));
}

static inline int pte_dirty(pte_t pte)
{
	return pte_get_bits(pte, _PAGE_DIRTY);
}

static inline int pte_young(pte_t pte)
{
	return pte_get_bits(pte, _PAGE_ACCESSED);
}

static inline int pmd_write(pmd_t pmd)
{
	return (pmd_val(pmd) & _PAGE_RW) && !(pmd_val(pmd) & _PAGE_PROTNONE);
}
#define pmd_write pmd_write

static inline int pmd_dirty(pmd_t pmd)
{
	return pmd_val(pmd) & _PAGE_DIRTY;
}

static inline int pmd_young(pmd_t pmd)
{
	return pmd_val(pmd) & _PAGE_ACCESSED;
}
#define pmd_young pmd_young

static inline pte_t pte_mkclean(pte_t pte)
{
	pte_clear_bits(pte, _PAGE_DIRTY);
	return pte;
}

static inline pte_t pte_mkold(pte_t pte)
{
	pte_clear_bits(pte, _PAGE_ACCESSED);
	return pte;
}

static inline pte_t pte_wrprotect(pte_t pte)
{
	pte_clear_bits(pte, _PAGE_RW);
	return pte;
}

static inline pmd_t pmd_mkold(pmd_t pmd)
{
	return __pmd(pmd_val(pmd) & ~_PAGE_ACCESSED);
}

static inline pmd_t pmd_mkclean(pmd_t pmd)
{
	return __pmd(pmd_val(pmd) & ~_PAGE_DIRTY);
}

static inline pmd_t pmd_mkdirty(pmd_t pmd)
{
	return __pmd(pmd_val(pmd) | _PAGE_DIRTY);
}

static inline pmd_t pmd_mkyoung(pmd_t pmd)
{
	return __pmd(pmd_val(pmd) | _PAGE_ACCESSED);
}

static inline pmd_t pmd_wrprotect(pmd_t pmd)
{
	return __pmd((pmd_val(pmd) & ~_PAGE_RW));
}

static inline pmd_t pmd_mkwrite_novma(pmd_t pmd)
{
	return __pmd(pmd_val(pmd) | _PAGE_RW);
}

static inline pmd_t pmd_mkhuge(pmd_t pmd)
{
	return __pmd(pmd_val(pmd) | _PAGE_PSE);
}

static inline pmd_t pmd_mkinvalid(pmd_t pmd)
{
	return __pmd(pmd_val(pmd) & ~(_PAGE_PRESENT | _PAGE_PROTNONE));
}

#ifdef CONFIG_HAVE_ARCH_USERFAULTFD_WP
static inline int pte_uffd_wp(pte_t pte)
{
	return pte_get_bits(pte, _PAGE_UFFD_WP);
}

static inline pte_t pte_mkuffd_wp(pte_t pte)
{
	pte = pte_wrprotect(pte);
	pte_set_bits(pte, _PAGE_UFFD_WP);
	return pte;
}

static inline pte_t pte_clear_uffd_wp(pte_t pte)
{
	pte_clear_bits(pte, _PAGE_UFFD_WP);
	return pte;
}

static inline int pmd_uffd_wp(pmd_t pmd)
{
	return pmd_val(pmd) & _PAGE_UFFD_WP;
}

static inline pmd_t pmd_mkuffd_wp(pmd_t pmd)
{
	return __pmd(pmd_val(pmd_wrprotect(pmd)) | _PAGE_UFFD_WP);
}

static inline pmd_t pmd_clear_uffd_wp(pmd_t pmd)
{
	return __pmd((pmd_val(pmd) & ~_PAGE_UFFD_WP));
}
#endif

static inline pte_t pte_mkdirty(pte_t pte)
{
	pte_set_bits(pte, _PAGE_DIRTY);
	return pte;
}

static inline pte_t pte_mkyoung(pte_t pte)
{
	pte_set_bits(pte, _PAGE_ACCESSED);
	return pte;
}

static inline pte_t pte_mkwrite_novma(pte_t pte)
{
	if (unlikely(pte_get_bits(pte,  _PAGE_RW)))
		return pte;
	pte_set_bits(pte, _PAGE_RW);
	return pte;
}

static inline int pte_swp_exclusive(pte_t pte)
{
	return pte_get_bits(pte, _PAGE_SWP_EXCLUSIVE);
}

static inline pte_t pte_swp_mkexclusive(pte_t pte)
{
	pte_set_bits(pte, _PAGE_SWP_EXCLUSIVE);
	return pte;
}

static inline pte_t pte_swp_clear_exclusive(pte_t pte)
{
	pte_clear_bits(pte, _PAGE_SWP_EXCLUSIVE);
	return pte;
}

#ifdef CONFIG_HAVE_ARCH_USERFAULTFD_WP
static inline pte_t pte_swp_mkuffd_wp(pte_t pte)
{
	pte_set_bits(pte, _PAGE_SWP_UFFD_WP);
	return pte;
}

static inline int pte_swp_uffd_wp(pte_t pte)
{
	return pte_get_bits(pte, _PAGE_SWP_UFFD_WP);
}

static inline pte_t pte_swp_clear_uffd_wp(pte_t pte)
{
	pte_clear_bits(pte, _PAGE_SWP_UFFD_WP);
	return pte;
}

static inline pmd_t pmd_swp_mkuffd_wp(pmd_t pmd)
{
	return __pmd(pmd_val(pmd) | _PAGE_SWP_UFFD_WP);
}

static inline int pmd_swp_uffd_wp(pmd_t pmd)
{
	return pmd_val(pmd) & _PAGE_SWP_UFFD_WP;
}

static inline pmd_t pmd_swp_clear_uffd_wp(pmd_t pmd)
{
	return __pmd(pmd_val(pmd) & ~_PAGE_SWP_UFFD_WP);
}
#endif

/*
 * hugetlb: a huge page is a PMD-level (2MB) leaf marked _PAGE_PSE. gflux is a
 * 4-level table (PGD->PUD->PMD->PTE) with P4D folded; only PMD huge pages are
 * currently supported.
 */
static inline pte_t pte_mkhuge(pte_t pte)
{
	pte_set_bits(pte, _PAGE_PSE);
	return pte;
}

static inline int pte_huge(pte_t pte)
{
	return pte_get_bits(pte, _PAGE_PSE);
}

/*
 * Conversion functions: convert a page and protection to a page entry,
 * and a page entry and page directory to the page they refer to.
 */

#ifndef phys_to_page
#define phys_to_page(phys) pfn_to_page(phys_to_pfn(phys))
#endif
#define __virt_to_page(virt) phys_to_page(__pa(virt))
#ifndef page_to_phys
#define page_to_phys(page) pfn_to_phys(page_to_pfn(page))
#endif
#define virt_to_page(addr) __virt_to_page((const unsigned long)addr)
#define mk_pte(page, pgprot) pfn_pte(page_to_pfn(page), (pgprot))

#define mk_pmd(page, pgprot) pfn_pmd(page_to_pfn(page), (pgprot))

static inline pmd_t pmd_modify(pmd_t pmd, pgprot_t newprot)
{
	unsigned long val = pmd_val(pmd);

	val &= _HPAGE_CHG_MASK;
	val |= pgprot_val(newprot) & ~_HPAGE_CHG_MASK;
	return __pmd(val);
}

#ifndef update_mmu_cache_range
static inline void update_mmu_cache_range(struct vm_fault *vmf,
					  struct vm_area_struct *vma,
					  unsigned long address, pte_t *ptep,
					  unsigned int nr)
{
}

#define update_mmu_cache(vma, address, ptep) \
	do {                                 \
	} while (0)
#else
#define update_mmu_cache(vma, address, ptep) \
	update_mmu_cache_range(NULL, vma, address, ptep, 1)
#endif

static inline void update_mmu_cache_pmd(struct vm_area_struct *vma,
					unsigned long address, pmd_t *pmdp){}

#endif /* _ASM_GFLUX_PGTABLE_MMU_H */
