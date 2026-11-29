/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_GFLUX_HOST_PGTABLE_H
#define _ASM_GFLUX_HOST_PGTABLE_H

#include <asm/ptpool.h>

#define _PAGE_PRESENT	0x001
#define _PAGE_RW	0x002
#define _PAGE_USER	0x004
#define _PAGE_PWT	0x008
#define _PAGE_PCD	0x010
#define _PAGE_ACCESSED	0x020
#define _PAGE_DIRTY	0x040
#define _PAGE_UFFD_WP	0x400	/* software available bit 10 */
#define _PAGE_EXEC	0x800	/* executable present PTE; swap uses it as offset */
#define _PAGE_NX	(1UL << 63)
#define GFLUX_PFN_MASK 0x000ffffffffff000UL
/* If _PAGE_PRESENT is clear, we use these: */
#define _PAGE_PROTNONE	0x100
#define _PAGE_SWP_UFFD_WP 0x040
#define _PAGE_SWP_EXCLUSIVE	0x080
#define _PAGE_PSE	0x080
#define USER_PTRS_PER_PGD 192

#define gflux_table_bad(value) \
	(((value) & ~(GFLUX_PFN_MASK | _PAGE_USER | _PAGE_ACCESSED | _PAGE_DIRTY)) != \
	 (_PAGE_PRESENT | _PAGE_RW))
#define p4d_bad(x) gflux_table_bad(p4d_val(x))
#define set_p4d(p4dptr, entry) gflux_pt_link(p4dptr, p4d_val(entry), 4)

#define pud_bad(x) gflux_table_bad(pud_val(x))
#define set_pud(pudptr, entry) gflux_pt_link(pudptr, pud_val(entry), 3)
#define set_pmd(pmdptr, entry) gflux_pt_link(pmdptr, pmd_val(entry), 2)

#define _PAGE_CHG_MASK	(GFLUX_PFN_MASK | _PAGE_ACCESSED | _PAGE_DIRTY | \
			 _PAGE_UFFD_WP)
#define _HPAGE_CHG_MASK	(GFLUX_PFN_MASK | _PAGE_ACCESSED | _PAGE_DIRTY | \
			 _PAGE_PSE | _PAGE_UFFD_WP)
#define __PAGE_KERNEL_EXEC                                              \
	 (_PAGE_PRESENT | _PAGE_RW | _PAGE_DIRTY | _PAGE_ACCESSED |       \
	  _PAGE_EXEC | _PAGE_USER)
#define PAGE_NONE	__pgprot(_PAGE_PROTNONE | _PAGE_ACCESSED | _PAGE_NX)
#define PAGE_SHARED	__pgprot(_PAGE_PRESENT | _PAGE_RW | _PAGE_USER | _PAGE_ACCESSED | _PAGE_NX)
#define PAGE_COPY	__pgprot(_PAGE_PRESENT | _PAGE_USER | _PAGE_ACCESSED | _PAGE_NX)
#define PAGE_READONLY PAGE_COPY
#define PAGE_SHARED_EXEC	__pgprot(_PAGE_PRESENT | _PAGE_RW | _PAGE_USER | \
				 _PAGE_ACCESSED | _PAGE_EXEC)
#define PAGE_COPY_EXEC	__pgprot(_PAGE_PRESENT | _PAGE_USER | \
			       _PAGE_ACCESSED | _PAGE_EXEC)
#define PAGE_READONLY_EXEC __pgprot(_PAGE_PRESENT | _PAGE_USER | \
				    _PAGE_ACCESSED | _PAGE_EXEC)
#define PAGE_KERNEL	__pgprot(_PAGE_PRESENT | _PAGE_RW | _PAGE_USER | _PAGE_DIRTY | _PAGE_ACCESSED | _PAGE_NX)
#define PAGE_KERNEL_EXEC	__pgprot(__PAGE_KERNEL_EXEC)

#define pmd_bad(x) gflux_table_bad(pmd_val(x))

/* Splitting temporarily clears P while retaining PSE; PROT_NONE likewise
 * remains a logical huge mapping that Linux must still be able to reclaim.
 */
#define pmd_present(x) (pmd_val(x) & (_PAGE_PRESENT | _PAGE_PROTNONE | _PAGE_PSE))
#define pmd_clear(xp) set_pmd(xp, __pmd(0))

static inline void set_pmd_at(struct mm_struct *mm, unsigned long addr,
			      pmd_t *pmdp, pmd_t pmd)
{
	set_pmd(pmdp, pmd);
}

/* Clear the gflux entry without issuing a host operation. */
static inline pte_t gflux_pte_clear_raw(pte_t *xp)
{
	return __pte(gflux_pt_exchange(xp, 0));
}

static inline void pte_clear(struct mm_struct *mm, unsigned long addr, pte_t *xp)
{
	gflux_pte_clear_raw(xp);
}

#ifdef CONFIG_TRANSPARENT_HUGEPAGE
static inline int pmd_trans_huge(pmd_t pmd)
{
	return !!(pmd_val(pmd) & _PAGE_PSE);
}
#define pmd_trans_huge pmd_trans_huge
#define pmdp_establish pmdp_establish
static inline pmd_t pmdp_establish(struct vm_area_struct *vma, unsigned long addr,
				  pmd_t *pmdp, pmd_t pmd)
{
	return __pmd(gflux_pt_link(pmdp, pmd_val(pmd), 2));
}
#define __HAVE_ARCH_PMDP_HUGE_GET_AND_CLEAR
static inline pmd_t pmdp_huge_get_and_clear(struct mm_struct *mm,
					  unsigned long addr, pmd_t *pmdp)
{
	return __pmd(gflux_pt_link(pmdp, 0, 2));
}
#define __HAVE_ARCH_PMDP_TEST_AND_CLEAR_YOUNG
static inline int pmdp_test_and_clear_young(struct vm_area_struct *vma,
					   unsigned long addr, pmd_t *pmdp)
{
	unsigned long old = READ_ONCE(pmdp->pmd);

	while (!try_cmpxchg(&pmdp->pmd, &old, old & ~_PAGE_ACCESSED))
		;
	return !!(old & _PAGE_ACCESSED);
}
#define __HAVE_ARCH_PMDP_SET_WRPROTECT
static inline void pmdp_set_wrprotect(struct mm_struct *mm, unsigned long addr,
				     pmd_t *pmdp)
{
	unsigned long old = READ_ONCE(pmdp->pmd);

	while (!try_cmpxchg(&pmdp->pmd, &old, old & ~_PAGE_RW))
		;
}
#endif

static inline void __set_pte(pte_t *pteptr, pte_t pteval)
{
	unsigned long old = READ_ONCE(pteptr->pte), next;

	/* Under the caller's PTL, a non-present entry has no hardware A/D
	 * updates to merge. Initial fault/fork publication needs one store,
	 * not a locked RMW. Present replacements retain the existing CAS rule.
	 */
	if (!(old & _PAGE_PRESENT)) {
		WRITE_ONCE(*pteptr, pteval);
		return;
	}

	do {
		next = pte_val(pteval);
		if ((old & _PAGE_PRESENT) && (next & _PAGE_PRESENT) &&
		    !((old ^ next) & GFLUX_PFN_MASK))
			next |= old & (_PAGE_ACCESSED | _PAGE_DIRTY);
	} while (!try_cmpxchg(&pteptr->pte, &old, next));
}

#define __HAVE_ARCH_PTEP_GET_AND_CLEAR
static inline pte_t ptep_get_and_clear(struct mm_struct *mm, unsigned long addr,
				      pte_t *ptep)
{
	return gflux_pte_clear_raw(ptep);
}

#define __HAVE_ARCH_PTEP_SET_WRPROTECT
static inline void ptep_set_wrprotect(struct mm_struct *mm, unsigned long addr,
				     pte_t *ptep)
{
	unsigned long old = READ_ONCE(ptep->pte);

	while (!try_cmpxchg(&ptep->pte, &old, old & ~_PAGE_RW))
		;
}

#define __HAVE_ARCH_PTEP_TEST_AND_CLEAR_YOUNG
static inline int ptep_test_and_clear_young(struct vm_area_struct *vma,
					   unsigned long addr, pte_t *ptep)
{
	unsigned long old = READ_ONCE(ptep->pte);

	while (!try_cmpxchg(&ptep->pte, &old, old & ~_PAGE_ACCESSED))
		;
	return !!(old & _PAGE_ACCESSED);
}

pte_t gflux_prepare_pte(struct mm_struct *mm, unsigned long addr, pte_t pte);

static inline void set_ptes(struct mm_struct *mm, unsigned long addr,
		pte_t *ptep, pte_t pte, unsigned int nr)
{
	unsigned int i;
	pte_t installed;

	/* Validate the whole batch before publishing any entry. */
	gflux_pt_check_mapping(mm, addr, ptep, nr);
	installed = gflux_prepare_pte(mm, addr, pte);
	for (i = 1; i < nr; i++)
		gflux_prepare_pte(mm, addr + i * PAGE_SIZE,
			__pte(pte_val(pte) + (unsigned long)i * PAGE_SIZE));

	/* Keep the first prepared PTE. In particular, the ordinary one-entry
	 * fault/mprotect/fork path must not repeat its admission work. The
	 * caller's page-table lock still protects publication; __set_pte keeps
	 * hardware A/D updates. Larger batches retain all-or-nothing preflight.
	 */
	for (;;) {
		__set_pte(ptep, installed);
		if (--nr == 0)
			break;
		addr += PAGE_SIZE;
		ptep++;
		pte = __pte_next_pfn(pte);
		installed = gflux_prepare_pte(mm, addr, pte);
	}
}
#define set_ptes set_ptes

#define __HAVE_ARCH_PTEP_MODIFY_PROT_TRANSACTION
static inline pte_t ptep_modify_prot_start(struct vm_area_struct *vma,
		unsigned long addr, pte_t *ptep)
{
	/* Retain Linux's get-and-clear transaction and its hardware A/D rules. */
	return ptep_get_and_clear(vma->vm_mm, addr, ptep);
}

static inline void ptep_modify_prot_commit(struct vm_area_struct *vma,
		unsigned long addr, pte_t *ptep, pte_t old, pte_t pte)
{
	/* start() made this PTE non-present under PTL, exactly as in Linux's
	 * __ptep_modify_prot_commit: there are no new hardware A/D updates to
	 * merge, so the prepared snapshot is published once.
	 */
	set_ptes(vma->vm_mm, addr, ptep, pte, 1);
}

/* Match upstream x86 ptep_set_access_flags: hardware owns A/D, and a write
 * fault may upgrade the same PFN to writable. x86 #PF invalidates the
 * faulting translation; other CPUs may take a harmless spurious #PF.
 * This does NOT replace ptep_clear_flush for a different PFN, or the
 * invalidation protocol for permission downgrades / page reclamation.
 */
#define __HAVE_ARCH_PTEP_SET_ACCESS_FLAGS
static inline int ptep_set_access_flags(struct vm_area_struct *vma,
		unsigned long address, pte_t *ptep, pte_t entry, int dirty)
{
	int changed = !pte_same(READ_ONCE(*ptep), entry);

	if (changed && dirty)
		set_ptes(vma->vm_mm, address, ptep, entry, 1);
	return changed;
}
#define flush_tlb_fix_spurious_fault(vma, address, ptep) do { } while (0)

#ifdef CONFIG_HUGETLB_PAGE
static inline int pmd_huge(pmd_t pmd)
{
	return !!(pmd_val(pmd) & _PAGE_PSE);
}

static inline int pud_huge(pud_t pud)
{
	return 0;	/* PUD huge pages (1GB) are not supported. */
}

#endif

static inline int pmd_leaf(pmd_t pmd)
{
	return !!(pmd_val(pmd) & _PAGE_PSE);
}
#define pmd_leaf pmd_leaf

static inline pte_t pte_modify(pte_t pte, pgprot_t newprot)
{
	pte_val(pte) = (pte_val(pte) & _PAGE_CHG_MASK) |
		(pgprot_val(newprot) & ~_PAGE_CHG_MASK);
	return pte;
}

/* Encode and de-code a swap entry */
#define __swp_type(x)			(((x).val >> 1) & 0x1f)
#define __swp_offset(x)			((x).val >> 12)

#define __swp_entry(type, offset) \
	((swp_entry_t) { ((unsigned long)(type) << 1) | ((unsigned long)(offset) << 12) })
#define __pte_to_swp_entry(pte) \
	((swp_entry_t) { pte_val(pte) })
#define __swp_entry_to_pte(x)		((pte_t) { (x).val })

#define HAVE_ARCH_UNMAPPED_AREA
#define HAVE_ARCH_UNMAPPED_AREA_TOPDOWN

#define _PAGE_GLOBAL 0x100

#endif /* _ASM_GFLUX_HOST_PGTABLE_H */
