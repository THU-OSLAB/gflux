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

int gflux_vmap_pte_range(pte_t *ptep, unsigned long addr, unsigned long end,
			pgprot_t prot, struct page **pages, int *index);
#define arch_vmap_pte_range gflux_vmap_pte_range
void gflux_vunmap_pte_range(pte_t *ptep, unsigned long addr, unsigned long end);
#define arch_vunmap_pte_range gflux_vunmap_pte_range

void set_pmd_at(struct mm_struct *mm, unsigned long addr, pmd_t *pmdp, pmd_t pmd);

/* Clear the gflux entry without issuing a host operation. */
static inline void gflux_pte_clear_raw(pte_t *xp)
{
	WRITE_ONCE(*xp, __pte(0));
}

void pte_clear(struct mm_struct *mm, unsigned long addr, pte_t *ptep);

/* A lazy MMU section queues its revokes and sends them in one host call. */
static inline void arch_enter_lazy_mmu_mode(void)
{
}
void arch_flush_lazy_mmu_mode(void);
static inline void arch_leave_lazy_mmu_mode(void)
{
	arch_flush_lazy_mmu_mode();
}

#ifdef CONFIG_TRANSPARENT_HUGEPAGE
static inline int pmd_trans_huge(pmd_t pmd)
{
	return (pmd_val(pmd) & (_PAGE_PRESENT | _PAGE_PSE)) ==
	       (_PAGE_PRESENT | _PAGE_PSE);
}
#define pmd_trans_huge pmd_trans_huge
#define pmdp_establish generic_pmdp_establish
#define __HAVE_ARCH_PMDP_HUGE_GET_AND_CLEAR
pmd_t pmdp_huge_get_and_clear(struct mm_struct *mm, unsigned long addr, pmd_t *pmdp);
#endif

static inline void __set_pte(pte_t *pteptr, pte_t pteval)
{
	WRITE_ONCE(*pteptr, pteval);
}

void set_ptes(struct mm_struct *mm, unsigned long addr,
	      pte_t *ptep, pte_t pte, unsigned int nr);
#define set_ptes set_ptes

/* Hardware never updates the guest software PTE. Keep the old entry
 * under the PTL so set_ptes can distinguish a downgrade from an unmap.
 */
#define __HAVE_ARCH_PTEP_MODIFY_PROT_TRANSACTION
static inline pte_t ptep_modify_prot_start(struct vm_area_struct *vma,
		unsigned long addr, pte_t *ptep)
{
	return READ_ONCE(*ptep);
}

static inline void ptep_modify_prot_commit(struct vm_area_struct *vma,
		unsigned long addr, pte_t *ptep, pte_t old, pte_t pte)
{
	set_ptes(vma->vm_mm, addr, ptep, pte, 1);
}

/*
 * Access-flag faults make an existing PTE more permissive. Fault completion
 * publishes its current PTE; a spurious flush would be redundant.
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

struct vm_fault;
void update_mmu_cache_range(struct vm_fault *vmf, struct vm_area_struct *vma,
			    unsigned long addr, pte_t *ptep, unsigned int nr);
#define update_mmu_cache_range update_mmu_cache_range

#endif /* _ASM_GFLUX_HOST_PGTABLE_H */
