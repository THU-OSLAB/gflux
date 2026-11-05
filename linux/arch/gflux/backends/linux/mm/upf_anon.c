// SPDX-License-Identifier: GPL-2.0
/* Private anonymous first writes without the host-alias fault machinery. */
#include <linux/gfp.h>
#include <linux/mm.h>
#include <linux/oom.h>
#include <linux/pagemap.h>
#include <linux/rmap.h>
#include <linux/sched.h>
#include <linux/swap.h>
#include <linux/userfaultfd_k.h>
#include <asm/pgalloc.h>
#include <asm/upf-fault.h>
#include "upf_internal.h"

#define FLUX_UPF_ANON_BATCH 8U

static bool anon_write_eligible(struct vm_area_struct *vma, unsigned int flags)
{
	unsigned long excluded = VM_SHARED | VM_EXEC | VM_SPECIAL | VM_HUGETLB |
				 VM_LOCKED_MASK | VM_GROWSDOWN | VM_GROWSUP |
				 VM_MERGEABLE;
	unsigned int required = FAULT_FLAG_USER | FAULT_FLAG_WRITE;
	unsigned int unsupported = FAULT_FLAG_INSTRUCTION | FAULT_FLAG_UNSHARE |
				   FAULT_FLAG_REMOTE | FAULT_FLAG_VMA_LOCK;

	/* Bulk allocation must not bypass a VMA memory policy or memcg charging. */
	if (IS_ENABLED(CONFIG_NUMA) || IS_ENABLED(CONFIG_MEMCG) ||
	    IS_ENABLED(CONFIG_TRANSPARENT_HUGEPAGE))
		return false;
	if ((flags & required) != required || (flags & unsupported))
		return false;
	return vma_is_anonymous(vma) && !vma->vm_file &&
	       (vma->vm_flags & VM_WRITE) && !(vma->vm_flags & excluded) &&
	       !userfaultfd_armed(vma);
}

/*
 * The caller holds mmap_lock and Linux's outer fault-accounting context.
 * Speculation stays within one VMA/PTE page and never waits for reclaim.
 * Every installed page retains ordinary Linux ownership, rmap and LRU state.
 */
vm_fault_t flux_upf_anon_write_fault(struct vm_area_struct *vma,
				    unsigned long address, unsigned int flags)
{
	struct mm_struct *mm = vma->vm_mm;
	struct page *pages[FLUX_UPF_ANON_BATCH] = { NULL };
	pte_t entries[FLUX_UPF_ANON_BATCH];
	pgd_t *pgd;
	p4d_t *p4d;
	pud_t *pud;
	pmd_t *pmd;
	pte_t *pte;
	spinlock_t *ptl;
	unsigned int wanted;
	unsigned int allocated;
	unsigned int installed = 0;
	unsigned int i;
	vm_fault_t result = VM_FAULT_FALLBACK;
	gfp_t gfp = GFP_NOWAIT | __GFP_HIGHMEM | __GFP_MOVABLE |
		    __GFP_ZERO | __GFP_NOWARN;

	if (mm != current->mm || !anon_write_eligible(vma, flags) ||
	    address < vma->vm_start ||
	    address >= vma->vm_end)
		return VM_FAULT_FALLBACK;

	address &= PAGE_MASK;
	pgd = pgd_offset(mm, address);
	p4d = p4d_alloc(mm, pgd, address);
	if (!p4d)
		return VM_FAULT_OOM;
	pud = pud_alloc(mm, p4d, address);
	if (!pud)
		return VM_FAULT_OOM;
	pmd = pmd_alloc(mm, pud, address);
	if (!pmd)
		return VM_FAULT_OOM;
	if (pmd_leaf(READ_ONCE(*pmd)))
		return VM_FAULT_FALLBACK;
	if (pte_alloc(mm, pmd))
		return VM_FAULT_OOM;

	wanted = min_t(unsigned long, FLUX_UPF_ANON_BATCH,
		       (vma->vm_end - address) >> PAGE_SHIFT);
	wanted = min_t(unsigned int, wanted, PTRS_PER_PTE - pte_index(address));
	pte = pte_offset_map(pmd, address);
	if (!pte)
		return VM_FAULT_FALLBACK;
	for (i = 0; i < wanted; i++) {
		if (!pte_none(ptep_get_lockless(pte + i)))
			break;
	}
	pte_unmap(pte);
	wanted = i;
	if (!wanted || anon_vma_prepare(vma))
		return VM_FAULT_FALLBACK;

	allocated = alloc_pages_bulk_array(gfp, wanted, pages);
	if (!allocated)
		return VM_FAULT_FALLBACK;

	pte = pte_offset_map_lock(mm, pmd, address, &ptl);
	if (!pte)
		goto release;
	result = check_stable_address_space(mm);
	if (result)
		goto unlock;
	for (i = 0; i < allocated; i++) {
		struct folio *folio = page_folio(pages[i]);
		unsigned long next = address + i * PAGE_SIZE;
		pte_t entry;

		/* A concurrent fault may have populated any prefix of the batch. */
		if (!pte_none(ptep_get(pte + i)))
			break;
		__folio_mark_uptodate(folio);
		entry = mk_pte(pages[i], vma->vm_page_prot);
		entry = pte_sw_mkyoung(entry);
		entries[i] = pte_mkwrite(pte_mkdirty(entry), vma);
		inc_mm_counter(mm, MM_ANONPAGES);
		folio_add_new_anon_rmap(folio, vma, next);
		folio_add_lru_vma(folio, vma);
		installed++;
	}
	if (installed) {
		flux_upf_publish_anon_ptes(address, pte, entries, installed);
		result = 0;
	} else {
		result = VM_FAULT_FALLBACK;
	}
unlock:
	pte_unmap_unlock(pte, ptl);
release:
	for (i = installed; i < allocated; i++)
		__free_page(pages[i]);
	return result;
}
