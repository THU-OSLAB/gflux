/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_FLUX_UPF_PGTABLE_H
#define _ASM_FLUX_UPF_PGTABLE_H

#include <asm/page.h>
#include <flux/arch/riscv/upf.h>

#define PFN_PTE_SHIFT FLUX_UPF_PPN_SHIFT
#define PMD_SHIFT (PAGE_SHIFT + FLUX_UPF_PT_INDEX_BITS)
#define PGDIR_SHIFT (PMD_SHIFT + FLUX_UPF_PT_INDEX_BITS)
#define PGDIR_SIZE (1UL << PGDIR_SHIFT)
#define PGDIR_MASK (~(PGDIR_SIZE - 1))
#define PMD_SIZE (1UL << PMD_SHIFT)
#define PMD_MASK (~(PMD_SIZE - 1))
#define PTRS_PER_PTE (1U << FLUX_UPF_PT_INDEX_BITS)
#define PTRS_PER_PMD PTRS_PER_PTE
#define PTRS_PER_PGD PTRS_PER_PTE
#define USER_PTRS_PER_PGD PTRS_PER_PGD
#define FIRST_USER_ADDRESS 0UL
/* The final PTE page contains resident ABI leaves without Linux VMAs. */
#define USER_PGTABLES_CEILING FLUX_RODATA_ADDR

#include <asm-generic/pgtable-nopud.h>
#include <linux/mm_types.h>
#include <asm/upf-tlb.h>
#include <uapi/asm/mpk.h>

#define _PAGE_PRESENT (1UL << 0)
#define _PAGE_READ (1UL << 1)
#define _PAGE_RW (1UL << 2)
#define _PAGE_EXEC (1UL << 3)
#define _PAGE_USER (1UL << 4)
#define _PAGE_GLOBAL (1UL << 5)
#define _PAGE_ACCESSED (1UL << 6)
#define _PAGE_DIRTY (1UL << 7)
#define _PAGE_SPECIAL (1UL << 8)
#define _PAGE_FAULT (1UL << 9)
#define _PAGE_XOL 0UL
#define _PAGE_PROTNONE 0UL
#define _PAGE_PSE (_PAGE_READ | _PAGE_EXEC)
#define _PAGE_UFFD_WP 0UL
#define _PAGE_SWP_UFFD_WP 0UL
#define _PAGE_SWP_EXCLUSIVE (1UL << 8)
#define _PAGE_KEY_MASK FLUX_UPF_PKEY_MASK
#define _PAGE_KEY(k) ((unsigned long)(k) << FLUX_UPF_PKEY_SHIFT)
#define _PAGE_MAXW FLUX_UPF_MAXWRITE
#define _PAGE_MAXX FLUX_UPF_MAXEXEC
#define _PAGE_DATA_BASE (_PAGE_FAULT | _PAGE_READ | _PAGE_USER | _PAGE_SPECIAL)
#define _PAGE_CHG_MASK                                                    \
	(FLUX_UPF_PPN_MASK | _PAGE_ACCESSED | _PAGE_DIRTY | _PAGE_FAULT | \
	 _PAGE_SPECIAL | _PAGE_MAXW | _PAGE_MAXX)
#define _HPAGE_CHG_MASK _PAGE_CHG_MASK
#define _PAGE_TABLE (_PAGE_FAULT | _PAGE_PRESENT)
#define _KERNPG_TABLE _PAGE_TABLE

#define PAGE_NONE __pgprot(_PAGE_DATA_BASE)
#define _PAGE_APP_FLAGS                                     \
	(_PAGE_DATA_BASE | _PAGE_PRESENT | _PAGE_ACCESSED | \
	 _PAGE_KEY(FLUX_MPK_APP_PKEY))
#define _PAGE_KERNEL_FLAGS                                                \
	(_PAGE_DATA_BASE | _PAGE_PRESENT | _PAGE_ACCESSED | _PAGE_DIRTY | \
	 _PAGE_RW | _PAGE_KEY(FLUX_MPK_KERNEL_PKEY))
#define PAGE_READONLY __pgprot(_PAGE_APP_FLAGS)
#define PAGE_COPY PAGE_READONLY
#define PAGE_SHARED __pgprot(_PAGE_APP_FLAGS | _PAGE_RW)
#define PAGE_READONLY_EXEC __pgprot(_PAGE_APP_FLAGS | _PAGE_EXEC)
#define PAGE_COPY_EXEC PAGE_READONLY_EXEC
#define PAGE_SHARED_EXEC __pgprot(_PAGE_APP_FLAGS | _PAGE_RW | _PAGE_EXEC)
#define PAGE_KERNEL __pgprot(_PAGE_KERNEL_FLAGS)
#define PAGE_KERNEL_EXEC __pgprot(_PAGE_KERNEL_FLAGS | _PAGE_EXEC)
#define __PAGE_KERNEL_EXEC (_PAGE_KERNEL_FLAGS | _PAGE_EXEC)

unsigned long flux_upf_data_pte(unsigned long pfn);
unsigned long flux_upf_data_pfn(unsigned long native_pte);
void *flux_upf_table_address(unsigned long native_pte);
void flux_upf_store_pte(pte_t *pte, pte_t value);
void flux_upf_store_pte_at(struct mm_struct *mm, unsigned long address,
			   pte_t *pte, pte_t value);
pte_t flux_upf_get_and_clear_pte(struct mm_struct *mm, unsigned long address,
				 pte_t *pte);
void flux_upf_store_directory(unsigned long *pointer, unsigned long value);
void flux_upf_populate(unsigned long *parent, void *child);
bool flux_upf_runtime_vma(struct vm_area_struct *vma);
bool flux_upf_access_permitted(pte_t pte, bool write);
#define pte_access_permitted(p, w) flux_upf_access_permitted(p, w)

#define pte_ERROR(e) pr_err("bad UPF PTE %lx\n", pte_val(e))
#define pmd_ERROR(e) pr_err("bad UPF PMD %lx\n", pmd_val(e))
#define pgd_ERROR(e) pr_err("bad UPF PGD %lx\n", pgd_val(e))
#define pud_none(x) (!(pud_val(x) & _PAGE_PRESENT))
#define pud_present(x) (!!(pud_val(x) & _PAGE_PRESENT))
#define pud_bad(x) ((pud_val(x) & ~FLUX_UPF_PPN_MASK) != _PAGE_TABLE)
#define pud_pgtable(x) ((pmd_t *)flux_upf_table_address(pud_val(x)))
#define pud_page(x) virt_to_page(flux_upf_table_address(pud_val(x)))
#define pud_clear(x) flux_upf_store_directory((unsigned long *)(x), 0)
#define pud_populate(mm, p, v) flux_upf_populate((unsigned long *)(p), (v))
#define set_pud(p, v) flux_upf_store_directory((unsigned long *)(p), pud_val(v))
#define pmd_none(x) (!(pmd_val(x) & _PAGE_PRESENT))
#define pmd_present(x) (!!(pmd_val(x) & _PAGE_PRESENT))
#define pmd_bad(x) ((pmd_val(x) & ~FLUX_UPF_PPN_MASK) != _PAGE_TABLE)
#define pmd_clear(x) flux_upf_store_directory((unsigned long *)(x), 0)
#define pmd_page_vaddr(x) ((unsigned long)flux_upf_table_address(pmd_val(x)))
#define pmd_page(x) virt_to_page(flux_upf_table_address(pmd_val(x)))
#define set_pmd(p, v) flux_upf_store_directory((unsigned long *)(p), pmd_val(v))
#define set_pmd_at(mm, a, p, v) set_pmd(p, v)
#define pmd_pfn(x) flux_upf_data_pfn(pmd_val(x))
#define pfn_pmd(pfn, prot) __pmd(flux_upf_data_pte(pfn) | pgprot_val(prot))
#define pfn_pte(pfn, prot) __pte(flux_upf_data_pte(pfn) | pgprot_val(prot))
#define pte_pfn(pte) flux_upf_data_pfn(pte_val(pte))
#define pte_page(pte) pfn_to_page(pte_pfn(pte))
#define pte_present(pte) \
	(!!(pte_val(pte) & (_PAGE_PRESENT | FLUX_UPF_PPN_MASK)))
static inline int pte_none(pte_t pte)
{
	return flux_upf_leaf_none(pte_val(pte));
}

static inline int pte_read(pte_t pte)
{
	return !!(pte_val(pte) & _PAGE_PRESENT);
}

static inline int pte_write(pte_t pte)
{
	return pte_read(pte) && (pte_val(pte) & _PAGE_RW);
}

static inline int pte_exec(pte_t pte)
{
	return pte_read(pte) && (pte_val(pte) & _PAGE_EXEC);
}

static inline int pte_dirty(pte_t pte)
{
	return !!(pte_val(pte) & _PAGE_DIRTY);
}

static inline int pte_young(pte_t pte)
{
	return !!(pte_val(pte) & _PAGE_ACCESSED);
}

static inline int pmd_leaf(pmd_t pmd)
{
	return !!(pmd_val(pmd) & _PAGE_PSE);
}
#define pmd_leaf pmd_leaf

static inline int pmd_write(pmd_t pmd)
{
	return !!(pmd_val(pmd) & _PAGE_RW);
}
#define pmd_write pmd_write

static inline int pmd_dirty(pmd_t pmd)
{
	return !!(pmd_val(pmd) & _PAGE_DIRTY);
}

static inline int pmd_young(pmd_t pmd)
{
	return !!(pmd_val(pmd) & _PAGE_ACCESSED);
}
#define pmd_young pmd_young

static inline pte_t pte_mkclean(pte_t pte)
{
	return __pte(pte_val(pte) & ~_PAGE_DIRTY);
}

static inline pte_t pte_mkold(pte_t pte)
{
	return __pte(pte_val(pte) & ~_PAGE_ACCESSED);
}

static inline pte_t pte_wrprotect(pte_t pte)
{
	return __pte(pte_val(pte) & ~_PAGE_RW);
}

static inline pte_t pte_mkread(pte_t pte)
{
	return __pte(pte_val(pte) | _PAGE_PRESENT);
}

static inline pte_t pte_mkdirty(pte_t pte)
{
	return __pte(pte_val(pte) | _PAGE_DIRTY);
}

static inline pte_t pte_mkyoung(pte_t pte)
{
	return __pte(pte_val(pte) | _PAGE_ACCESSED);
}

static inline pte_t pte_mkwrite_novma(pte_t pte)
{
	return __pte(pte_val(pte) | _PAGE_RW);
}

static inline pte_t pte_modify(pte_t pte, pgprot_t prot)
{
	return __pte((pte_val(pte) & _PAGE_CHG_MASK) | pgprot_val(prot));
}

static inline pmd_t pmd_modify(pmd_t pmd, pgprot_t prot)
{
	return __pmd((pmd_val(pmd) & _HPAGE_CHG_MASK) | pgprot_val(prot));
}

/*
 * This backend retains base-page tables; unsupported huge/swap hooks must not
 * acquire ownership of their native table frames through generic MM helpers.
  */
static inline pte_t pte_mkhuge(pte_t pte)
{
	return pte;
}

static inline int pte_huge(pte_t pte)
{
	return 0;
}

static inline int pte_swp_exclusive(pte_t pte)
{
	return 0;
}

static inline pte_t pte_swp_mkexclusive(pte_t pte)
{
	return pte;
}

static inline pte_t pte_swp_clear_exclusive(pte_t pte)
{
	return pte;
}

static inline void __set_pte(pte_t *ptep, pte_t pte)
{
	flux_upf_store_pte(ptep, pte);
}

static inline void pte_clear(struct mm_struct *mm, unsigned long address,
			     pte_t *ptep)
{
	flux_upf_store_pte_at(mm, address, ptep, __pte(0));
}

static inline void __set_ptes(struct mm_struct *mm, unsigned long address,
			      pte_t *ptep, pte_t pte, unsigned int nr)
{
	bool batch = nr > 1;
	unsigned long pfn = nr > 1 ? pte_pfn(pte) : 0;
	pgprot_t prot = __pgprot(
		pte_val(pte) & ~(FLUX_UPF_PPN_MASK | _PAGE_MAXW | _PAGE_MAXX));

	if (batch)
		flux_upf_enter_lazy_mmu_mode();
	while (nr--) {
		flux_upf_store_pte_at(mm, address, ptep, pte);
		if (!nr)
			break;
		/*
		 * Flux PFNs are contiguous; their imported native PFNs need not be.
		 * Reload each resource's ceilings together with its native PFN.
		 * Decode the first Flux PFN once, and never construct an unused PTE.
		  */
		pte = pfn_pte(++pfn, prot);
		address += PAGE_SIZE;
		ptep++;
	}
	if (batch)
		flux_upf_leave_lazy_mmu_mode();
}
#define set_ptes(mm, address, ptep, pte, nr) \
	__set_ptes(mm, address, ptep, pte, nr)

#define __HAVE_ARCH_ENTER_LAZY_MMU_MODE
#define arch_enter_lazy_mmu_mode flux_upf_enter_lazy_mmu_mode
#define arch_leave_lazy_mmu_mode flux_upf_leave_lazy_mmu_mode
#define arch_flush_lazy_mmu_mode flux_upf_flush_lazy_mmu_mode

/*
 * Managed A/D faults are handled under the PTE lock; hardware does not update
 * these leaves asynchronously. Data-only protection changes keep their PFN
 * bound. Executable transitions retain synchronous withdrawal before publish,
 * so a stale writable/executable translation cannot overlap the new policy.
  */
#define __HAVE_ARCH_PTEP_MODIFY_PROT_TRANSACTION
static inline pte_t ptep_modify_prot_start(struct vm_area_struct *vma,
					   unsigned long address, pte_t *ptep)
{
	return READ_ONCE(*ptep);
}

static inline void ptep_modify_prot_commit(struct vm_area_struct *vma,
					   unsigned long address, pte_t *ptep,
					   pte_t old, pte_t pte)
{
	if ((pte_val(old) | pte_val(pte)) & _PAGE_EXEC)
		flux_upf_store_pte_at(vma->vm_mm, address, ptep, __pte(0));
	flux_upf_store_pte_at(vma->vm_mm, address, ptep, pte);
}

#define __HAVE_ARCH_PTEP_GET_AND_CLEAR
static inline pte_t ptep_get_and_clear(struct mm_struct *mm,
				       unsigned long address, pte_t *ptep)
{
	pte_t old = READ_ONCE(*ptep);

	pte_clear(mm, address, ptep);
	return old;
}

/*
 * Full clear callers retain old pages in an mmu_gather. The outer lazy leave
 * or an explicit gather flush completes all queued invalidations first.
  */
#define __HAVE_ARCH_PTEP_GET_AND_CLEAR_FULL
static inline pte_t ptep_get_and_clear_full(struct mm_struct *mm,
					    unsigned long address, pte_t *ptep,
					    int full)
{
	return flux_upf_get_and_clear_pte(mm, address, ptep);
}

#define __HAVE_ARCH_PTEP_SET_WRPROTECT
static inline void ptep_set_wrprotect(struct mm_struct *mm,
				      unsigned long address, pte_t *ptep)
{
	flux_upf_store_pte_at(mm, address, ptep,
			      pte_wrprotect(READ_ONCE(*ptep)));
}

#define __HAVE_ARCH_PTEP_TEST_AND_CLEAR_YOUNG
static inline int ptep_test_and_clear_young(struct vm_area_struct *vma,
					    unsigned long address, pte_t *ptep)
{
	pte_t old = READ_ONCE(*ptep);

	if (pte_young(old))
		flux_upf_store_pte_at(vma->vm_mm, address, ptep,
				      pte_mkold(old));
	return pte_young(old);
}

#define __HAVE_ARCH_PTE_SAME
static inline int pte_same(pte_t a, pte_t b)
{
	return pte_val(a) == pte_val(b);
}

#define __HAVE_ARCH_PTEP_SET_ACCESS_FLAGS
int ptep_set_access_flags(struct vm_area_struct *vma, unsigned long address,
			  pte_t *ptep, pte_t entry, int dirty);

#define __HAVE_ARCH_UPDATE_MMU_TLB
void update_mmu_tlb(struct vm_area_struct *vma, unsigned long address,
		    pte_t *ptep);

/* PTE writers have already completed the required native TLB maintenance. */
static inline void update_mmu_cache_range(struct vm_fault *vmf,
					  struct vm_area_struct *vma,
					  unsigned long address, pte_t *ptep,
					  unsigned int nr)
{
}

#define update_mmu_cache(v, a, p) \
	do {                      \
	} while (0)

static inline void update_mmu_cache_pmd(struct vm_area_struct *vma,
					unsigned long address, pmd_t *pmd)
{
}

#define phys_to_page(p) pfn_to_page(phys_to_pfn(p))
#define __virt_to_page(v) phys_to_page(__pa(v))
#define page_to_phys(p) pfn_to_phys(page_to_pfn(p))
#define virt_to_page(v) __virt_to_page((unsigned long)(v))
#define mk_pte(p, prot) pfn_pte(page_to_pfn(p), prot)
#define mk_pmd(p, prot) pfn_pmd(page_to_pfn(p), prot)
#define ZERO_PAGE(vaddr) virt_to_page(empty_zero_page)
#define __swp_type(x) (((x).val >> 5) & 0x1f)
#define __swp_offset(x) ((x).val >> 11)
#define __swp_entry(t, o) ((swp_entry_t){ ((t) << 5) | ((o) << 11) })
#define __pte_to_swp_entry(p) ((swp_entry_t){ pte_val(p) })
#define __swp_entry_to_pte(x) __pte((x).val)
#define HAVE_ARCH_UNMAPPED_AREA
#define flush_tlb_fix_spurious_fault(v, a, p) \
	do {                                  \
	} while (0)
extern pgd_t swapper_pg_dir[PTRS_PER_PGD];
extern void *empty_zero_page;
#endif
