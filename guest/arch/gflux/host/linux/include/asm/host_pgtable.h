/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_GFLUX_HOST_PGTABLE_H
#define _ASM_GFLUX_HOST_PGTABLE_H

#define _PAGE_PRESENT 0x001
#define _PAGE_RW 0x020
#define _PAGE_USER 0x040
#define _PAGE_ACCESSED 0x080
#define _PAGE_DIRTY 0x100
#define _PAGE_UFFD_WP 0x200 /* userfaultfd write-protected present entry */
#define _PAGE_EXEC 0x800 /* executable present PTE; swap uses it as offset */
/* If _PAGE_PRESENT is clear, we use these: */
#define _PAGE_PROTNONE \
	0x010 /* if the user mapped it with PROT_NONE; pte_present gives true */
#define _PAGE_SWP_UFFD_WP 0x008 /* userfaultfd write-protected swap entry */
#define _PAGE_SWP_EXCLUSIVE 0x400
#define _PAGE_PSE 0x008 /* huge (2MB PMD) page marker for hugetlb */
#define GFLUX_PFN_MASK PAGE_MASK
#define USER_PTRS_PER_PGD 256

#define p4d_bad(x) ((p4d_val(x) & (~PAGE_MASK & ~_PAGE_USER)) != _KERNPG_TABLE)
#define set_p4d(p4dptr, p4dval) (*(p4dptr) = (p4dval))

#define pud_bad(x) ((pud_val(x) & (~PAGE_MASK & ~_PAGE_USER)) != _KERNPG_TABLE)
#define set_pud(pudptr, pudval) (*(pudptr) = (pudval))

#define set_pmd(pmdptr, pmdval) (*(pmdptr) = (pmdval))

#define _PAGE_CHG_MASK \
	(PAGE_MASK | _PAGE_ACCESSED | _PAGE_DIRTY | _PAGE_UFFD_WP)
#define _HPAGE_CHG_MASK \
	(PAGE_MASK | _PAGE_ACCESSED | _PAGE_DIRTY | _PAGE_PSE | _PAGE_UFFD_WP)
#define __PAGE_KERNEL_EXEC \
	(_PAGE_PRESENT | _PAGE_RW | _PAGE_DIRTY | _PAGE_ACCESSED | _PAGE_EXEC)
#define PAGE_NONE __pgprot(_PAGE_PROTNONE | _PAGE_ACCESSED)
#define PAGE_SHARED \
	__pgprot(_PAGE_PRESENT | _PAGE_RW | _PAGE_USER | _PAGE_ACCESSED)
#define PAGE_COPY __pgprot(_PAGE_PRESENT | _PAGE_USER | _PAGE_ACCESSED)
#define PAGE_READONLY __pgprot(_PAGE_PRESENT | _PAGE_USER | _PAGE_ACCESSED)
#define PAGE_SHARED_EXEC                                                  \
	__pgprot(_PAGE_PRESENT | _PAGE_RW | _PAGE_USER | _PAGE_ACCESSED | \
		 _PAGE_EXEC)
#define PAGE_COPY_EXEC \
	__pgprot(_PAGE_PRESENT | _PAGE_USER | _PAGE_ACCESSED | _PAGE_EXEC)
#define PAGE_READONLY_EXEC \
	__pgprot(_PAGE_PRESENT | _PAGE_USER | _PAGE_ACCESSED | _PAGE_EXEC)
#define PAGE_KERNEL \
	__pgprot(_PAGE_PRESENT | _PAGE_RW | _PAGE_DIRTY | _PAGE_ACCESSED)
#define PAGE_KERNEL_EXEC __pgprot(__PAGE_KERNEL_EXEC)

#define pmd_bad(x) ((pmd_val(x) & (~PAGE_MASK & ~_PAGE_USER)) != _KERNPG_TABLE)

#define pmd_present(x) (pmd_val(x) & _PAGE_PRESENT)
#define pmd_clear(xp)               \
	do {                        \
		pmd_val(*(xp)) = 0; \
	} while (0)

void mmap_pages_for_ptes(struct mm_struct *mm, unsigned long va,
			 unsigned int nr, pte_t pte);
void munmap_page_for_pte(unsigned long addr, pte_t *xp);

int gflux_vmap_pte_range(pte_t *ptep, unsigned long addr, unsigned long end,
			pgprot_t prot, struct page **pages, int *index);
#define arch_vmap_pte_range gflux_vmap_pte_range
void gflux_vunmap_pte_range(pte_t *ptep, unsigned long addr, unsigned long end);
#define arch_vunmap_pte_range gflux_vunmap_pte_range

static inline void set_pmd_at(struct mm_struct *mm, unsigned long addr,
			      pmd_t *pmdp, pmd_t pmd)
{
	WRITE_ONCE(*pmdp, pmd);
	if ((pmd_val(pmd) & (_PAGE_PRESENT | _PAGE_PSE)) ==
	    (_PAGE_PRESENT | _PAGE_PSE))
		mmap_pages_for_ptes(mm, addr & PMD_MASK, 1,
				    __pte(pmd_val(pmd)));
}

/* Clear the gflux entry without issuing a host operation. */
static inline pte_t gflux_pte_clear_raw(pte_t *xp)
{
	pte_t old = READ_ONCE(*xp);
	WRITE_ONCE(*xp, __pte(0));
	return old;
}

static inline void pte_clear(struct mm_struct *mm, unsigned long addr,
			     pte_t *xp)
{
	pte_t old = gflux_pte_clear_raw(xp);

	if (pte_present(old))
		munmap_page_for_pte(addr, xp);
}

#ifdef CONFIG_TRANSPARENT_HUGEPAGE
static inline int pmd_trans_huge(pmd_t pmd)
{
	return (pmd_val(pmd) & (_PAGE_PRESENT | _PAGE_PSE)) ==
	       (_PAGE_PRESENT | _PAGE_PSE);
}
#define pmd_trans_huge pmd_trans_huge
#define pmdp_establish generic_pmdp_establish
#endif

static inline void __set_pte(pte_t *pteptr, pte_t pteval)
{
	WRITE_ONCE(*pteptr, pteval);
}

static inline void set_ptes(struct mm_struct *mm, unsigned long addr,
			      pte_t *ptep, pte_t pte, unsigned int nr)
{
	unsigned long first_addr = addr;
	unsigned int first_nr = nr;
	pte_t first_pte = pte;

	for (;;) {
		__set_pte(ptep, pte);
		if (--nr == 0)
			break;
		ptep++;
		pte = __pte_next_pfn(pte);
	}

	if (pte_present(first_pte))
		mmap_pages_for_ptes(mm, first_addr, first_nr, first_pte);
}
#define set_ptes set_ptes

/*
 * Access-flag faults only make an existing PTE more permissive. set_ptes()
 * synchronizes its active host alias; fault completion repairs an absent
 * projection if that installation could not finish. A spurious-fault flush
 * would revoke the synchronized alias and force the same work again.
 * Page replacement and permission downgrades retain normal TLB revocation.
 */
#define flush_tlb_fix_spurious_fault(vma, address, ptep) \
	do {                                             \
	} while (0)

#ifdef CONFIG_HUGETLB_PAGE
static inline int pmd_huge(pmd_t pmd)
{
	return (pmd_val(pmd) & (_PAGE_PRESENT | _PAGE_PSE)) ==
	       (_PAGE_PRESENT | _PAGE_PSE);
}

static inline int pud_huge(pud_t pud)
{
	return 0; /* PUD huge pages (1GB) are not supported. */
}

#endif

static inline int pmd_leaf(pmd_t pmd)
{
	return (pmd_val(pmd) & (_PAGE_PRESENT | _PAGE_PSE)) ==
	       (_PAGE_PRESENT | _PAGE_PSE);
}
#define pmd_leaf pmd_leaf

static inline pte_t pte_modify(pte_t pte, pgprot_t newprot)
{
	pte_set_val(pte, (pte_val(pte) & _PAGE_CHG_MASK), newprot);
	return pte;
}

/* Encode and de-code a swap entry */
#define __swp_type(x) (((x).val >> 5) & 0x1f)
#define __swp_offset(x) ((x).val >> 11)

#define __swp_entry(type, offset) \
	((swp_entry_t){ ((type) << 5) | ((offset) << 11) })
#define __pte_to_swp_entry(pte) ((swp_entry_t){ pte_val(pte) })
#define __swp_entry_to_pte(x) ((pte_t){ (x).val })

#define HAVE_ARCH_UNMAPPED_AREA

int arch_prepare_mmap(unsigned long addr, unsigned long len, unsigned long flags);
#define arch_prepare_mmap arch_prepare_mmap
void arch_complete_mmap(struct vm_area_struct *vma);
#define arch_complete_mmap arch_complete_mmap

/* x86 hardware PTE flag used when writing host page tables. */
#ifndef _PAGE_GLOBAL
#define _PAGE_GLOBAL 0x800
#endif

#endif /* _ASM_GFLUX_HOST_PGTABLE_H */
