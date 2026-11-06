// SPDX-License-Identifier: GPL-2.0
/*
 * Native Sv39 leaf mappings, Linux MM hooks and managed A/D/rekey updates.
 * Page-table allocation and root ownership live in upf_pgtable.c; hardware
 * and software CPU invalidation are implemented in upf_tlb.c.
 */
#include <linux/mm.h>
#include <linux/mman.h>
#include <linux/sched.h>
#include <asm/host_mm.h>
#include <asm/processor.h>
#include <asm/upf.h>
#include <asm/upf-tlb.h>
#include <uapi/asm/flux_ops.h>
#include "upf_internal.h"

#define NATIVE_PERM_MASK (FLUX_UPF_PERM_MASK | _PAGE_ACCESSED | _PAGE_DIRTY)

static const pgprot_t protection_map[16] = {
	[VM_NONE] = PAGE_NONE,
	[VM_READ] = PAGE_READONLY,
	[VM_WRITE] = PAGE_COPY,
	[VM_READ | VM_WRITE] = PAGE_COPY,
	[VM_EXEC] = PAGE_READONLY_EXEC,
	[VM_READ | VM_EXEC] = PAGE_READONLY_EXEC,
	[VM_WRITE | VM_EXEC] = PAGE_COPY_EXEC,
	[VM_READ | VM_WRITE | VM_EXEC] = PAGE_COPY_EXEC,
	[VM_SHARED] = PAGE_NONE,
	[VM_SHARED | VM_READ] = PAGE_READONLY,
	[VM_SHARED | VM_WRITE] = PAGE_SHARED,
	[VM_SHARED | VM_READ | VM_WRITE] = PAGE_SHARED,
	[VM_SHARED | VM_EXEC] = PAGE_READONLY_EXEC,
	[VM_SHARED | VM_READ | VM_EXEC] = PAGE_READONLY_EXEC,
	[VM_SHARED | VM_WRITE | VM_EXEC] = PAGE_SHARED_EXEC,
	[VM_SHARED | VM_READ | VM_WRITE | VM_EXEC] = PAGE_SHARED_EXEC,
};

pgprot_t vm_get_page_prot(unsigned long flags)
{
	return protection_map[flags &
			      (VM_READ | VM_WRITE | VM_EXEC | VM_SHARED)];
}
EXPORT_SYMBOL(vm_get_page_prot);

/* Withdrawal completes before the caller binds or releases the old frame. */
static void unbind_leaf(const struct flux_upf_leaf *leaf)
{
	enum flux_upf_status status;

	do {
		status = flux_upf_leaf_clear(leaf->pte);
	} while (status == FLUX_UPF_RETRY);
	BUG_ON(status != FLUX_UPF_OK);
	flux_upf_sync_leaf(leaf);
}

/*
 * Gather-only clear: the Linux caller retains the old frame until lazy leave
 * or an explicit TLB flush. Ordinary pte_clear and PFN replacement stay sync.
 */
pte_t flux_upf_get_and_clear_pte(struct mm_struct *mm, unsigned long address,
				 pte_t *pte)
{
	struct flux_upf_leaf leaf = flux_upf_leaf_for_pointer(pte);
	pte_t old = READ_ONCE(*pte);
	enum flux_upf_status status;

	BUG_ON(leaf.address != address);
	if (address >= FLUX_RODATA_ADDR || pte_none(old))
		return old;
	do {
		status = flux_upf_leaf_clear(leaf.pte);
	} while (status == FLUX_UPF_RETRY);
	BUG_ON(status != FLUX_UPF_OK);
	WRITE_ONCE(*pte, __pte(READ_ONCE(*leaf.pte)));
	flux_upf_defer_leaf(&leaf);
	return old;
}

static void bind_leaf(const struct flux_upf_leaf *leaf, unsigned long next)
{
	unsigned long pfn = flux_upf_data_pfn(next);
	struct page *page;
	enum flux_upf_status status;

	page = pfn_to_page(pfn);
	if (!leaf->shared)
		BUG_ON(PageSlab(page) || PageTable(page) ||
		       (PageReserved(page) &&
			page != ZERO_PAGE(leaf->address)));
	do {
		status = flux_upf_leaf_bind(leaf->pte, page_address(page));
	} while (status == FLUX_UPF_RETRY);
	BUG_ON(status != FLUX_UPF_OK);
}

static unsigned long leaf_permission_operand(unsigned long old,
					     unsigned long next, bool unbound)
{
	unsigned long operand = (next & FLUX_UPF_PERM_MASK) |
				FLUX_UPF_PERM_FAULT;

	/* UNBIND cleared A/D, irrespective of their values before withdrawal. */
	if (unbound || ((next ^ old) & (_PAGE_ACCESSED | _PAGE_DIRTY)))
		operand |= FLUX_UPF_PERM_UPDATE_AD |
			   (next & (_PAGE_ACCESSED | _PAGE_DIRTY));
	if ((next & _PAGE_KEY_MASK) != (old & _PAGE_KEY_MASK))
		operand |= FLUX_UPF_PERM_UPDATE_KEY |
			   (((next & _PAGE_KEY_MASK) >> FLUX_UPF_PKEY_SHIFT)
			    << FLUX_UPF_PERM_KEY_SHIFT);
	return operand;
}

/*
 * Linux holds the owning mm's PTE lock. Decode once, then keep withdrawal,
 * binding and permission publication ordered around their required fences.
 */
static void store_leaf(const struct flux_upf_leaf *leaf, pte_t value,
		       bool flush_new)
{
	unsigned long old;
	unsigned long next = pte_val(value);
	unsigned long operand;
	enum flux_upf_status status;
	bool empty;
	bool unbound = false;

	/* Both pages are installed by the root owner, outside Linux page rmap. */
	if (leaf->address >= FLUX_RODATA_ADDR)
		return;
	old = READ_ONCE(*leaf->pte);
	empty = flux_upf_leaf_none(old);
	if (pte_none(value)) {
		if (!empty)
			unbind_leaf(leaf);
		return;
	}
	next |= FLUX_UPF_PERM_FAULT;
	if (!((old ^ next) &
	      (FLUX_UPF_PPN_MASK | NATIVE_PERM_MASK | _PAGE_KEY_MASK)))
		return;
	if ((next & FLUX_UPF_PPN_MASK) != (old & FLUX_UPF_PPN_MASK)) {
		if (!empty) {
			unbind_leaf(leaf);
			unbound = true;
		}
		bind_leaf(leaf, next);
	}
	operand = leaf_permission_operand(old, next, unbound);
	do {
		status = flux_upf_leaf_perm(leaf->pte, operand);
	} while (status == FLUX_UPF_RETRY);
	/* No failed transaction can return to Linux and release its resources. */
	BUG_ON(status != FLUX_UPF_OK);
	if (!empty ||
	    (leaf->address >= VMALLOC_START && leaf->address < VMALLOC_END)) {
		if (empty ||
		    (next & FLUX_UPF_PPN_MASK) == (old & FLUX_UPF_PPN_MASK))
			flux_upf_defer_leaf(leaf);
		else
			flux_upf_sync_leaf(leaf);
	} else if (flush_new && leaf->proc_key == current_proc_key()) {
		flux_upf_local_flush(leaf->address);
	}
}

void flux_upf_store_pte_at(struct mm_struct *mm, unsigned long address,
			   pte_t *pte, pte_t value)
{
	struct flux_upf_leaf leaf = flux_upf_leaf_for_pointer(pte);

	/*
	 * Shared vmalloc leaves belong to init_mm; the table descriptor identifies
	 * their owner independently of the Linux hook's mm argument.
	 */
	BUG_ON(leaf.address != address);
	if (leaf.address >= FLUX_RODATA_ADDR)
		return;
	store_leaf(&leaf, value, true);
	WRITE_ONCE(*pte, __pte(READ_ONCE(*leaf.pte)));
}

void flux_upf_store_pte(pte_t *pte, pte_t value)
{
	struct flux_upf_leaf leaf = flux_upf_leaf_for_pointer(pte);

	if (leaf.address >= FLUX_RODATA_ADDR)
		return;
	store_leaf(&leaf, value, true);
	WRITE_ONCE(*pte, __pte(READ_ONCE(*leaf.pte)));
}

void flux_upf_publish_anon_ptes(unsigned long address, pte_t *pte,
				const pte_t *entries, unsigned int nr)
{
	struct flux_upf_leaf leaf = flux_upf_leaf_for_pointer(pte);
	unsigned int i;

	BUG_ON(!nr || nr > PTRS_PER_PTE - pte_index(address));
	BUG_ON(leaf.address != address || leaf.shared ||
	       leaf.proc_key != current_proc_key());
	for (i = 0; i < nr; i++) {
		BUG_ON(!pte_none(READ_ONCE(pte[i])));
		store_leaf(&leaf, entries[i], false);
		WRITE_ONCE(pte[i], __pte(READ_ONCE(*leaf.pte)));
		leaf.pte++;
		leaf.address += PAGE_SIZE;
	}
	/* Retire local negative translations after the complete zeroed batch. */
	flux_upf_local_flush(nr == 1 ? address : 0);
}

/*
 * Linux already holds the PTE lock. A concurrent publisher or an unchanged
 * access PTE needs only local translation maintenance, including read/fetch
 * faults for which generic MM intentionally omits the spurious-write hook.
 * Remote-mm walkers must not invalidate the current address space instead.
 */
void update_mmu_tlb(struct vm_area_struct *vma, unsigned long address,
		    pte_t *ptep)
{
	if (vma->vm_mm == current->mm)
		flux_upf_local_flush(address);
}

int ptep_set_access_flags(struct vm_area_struct *vma, unsigned long address,
			  pte_t *ptep, pte_t entry, int dirty)
{
	int changed = !pte_same(READ_ONCE(*ptep), entry);

	if (changed)
		flux_upf_store_pte_at(vma->vm_mm, address, ptep, entry);
	else
		update_mmu_tlb(vma, address, ptep);
	return changed;
}

static pte_t *lookup_pte(struct mm_struct *mm, unsigned long address)
{
	pgd_t *pgd = pgd_offset(mm, address);
	pud_t *pud;
	pmd_t *pmd;

	if (pgd_none(*pgd) || pgd_bad(*pgd))
		return NULL;
	pud = pud_offset(p4d_offset(pgd, address), address);
	if (pud_none(*pud) || pud_bad(*pud))
		return NULL;
	pmd = pmd_offset(pud, address);
	if (pmd_none(*pmd) || pmd_bad(*pmd) || pmd_leaf(*pmd))
		return NULL;
	return pte_offset_kernel(pmd, address);
}

bool flux_user_alias_addr_valid(unsigned long address)
{
	return address < TASK_SIZE &&
	       (address < VMALLOC_START || address >= VMALLOC_END);
}

/* Signal-side probes must neither sleep nor dereference a retired PTE page. */
static bool snapshot_pte(struct mm_struct *mm, unsigned long address,
			 pte_t *value)
{
	pte_t *pte;
	unsigned long flags;
	bool found = false;

	if (!mm || address >= TASK_SIZE || !mmap_read_trylock(mm))
		return false;
	if (!spin_trylock_irqsave(&mm->page_table_lock, flags)) {
		mmap_read_unlock(mm);
		return false;
	}
	pte = lookup_pte(mm, address);
	if (pte) {
		*value = READ_ONCE(*pte);
		found = true;
	}
	spin_unlock_irqrestore(&mm->page_table_lock, flags);
	mmap_read_unlock(mm);
	return found;
}

/*
 * Common MM hooks retain their existing names. Repair here only drops
 * a stale local translation of an already valid native PTE; it maps no alias.
 */
bool flux_user_pte_present(struct mm_struct *mm, unsigned long address)
{
	pte_t pte;

	return snapshot_pte(mm, address, &pte) && pte_present(pte);
}

bool flux_repair_present_user_alias_atomic(struct mm_struct *mm,
					   unsigned long address,
					   unsigned int flags)
{
	pte_t pte;

	if (!snapshot_pte(mm, address, &pte))
		return false;
	if (!pte_read(pte) || !pte_young(pte) ||
	    ((flags & FAULT_FLAG_WRITE) &&
	     (!pte_write(pte) || !pte_dirty(pte))) ||
	    ((flags & FAULT_FLAG_INSTRUCTION) && !pte_exec(pte)))
		return false;
	if (mm != &init_mm &&
	    !flux_upf_access_permitted(pte, flags & FAULT_FLAG_WRITE))
		return false;
	flux_upf_local_flush(address);
	return true;
}

int flux_ensure_kernel_vmalloc_alias(unsigned long address, bool write)
{
	unsigned int flags = write ? FAULT_FLAG_WRITE : 0;

	return flux_repair_present_user_alias_atomic(&init_mm, address, flags) ?
		       0 :
		       -EFAULT;
}

bool flux_upf_runtime_vma(struct vm_area_struct *vma)
{
	return vma->vm_start >= FLUX_RODATA_ADDR;
}

bool flux_upf_access_permitted(pte_t pte, bool write)
{
	if (!pte_read(pte) || (write && !pte_write(pte)))
		return false;
	/* Population precedes rekey; byte scanning uses direct monitor accesses. */
	if (((pte_val(pte) & _PAGE_KEY_MASK) >> FLUX_UPF_PKEY_SHIFT) ==
	    FLUX_MPK_KERNEL_PKEY)
		return false;
	return true;
}

int flux_upf_rekey_range(unsigned long start, unsigned long nr,
			 unsigned int key)
{
	unsigned long address;
	struct mm_struct *mm = current->mm;
	int error = 0;

	if (!mm || key >= (1U << FLUX_UPF_PKEY_BITS) || !PAGE_ALIGNED(start) ||
	    start >= FLUX_RODATA_ADDR ||
	    nr > (FLUX_RODATA_ADDR - start) >> PAGE_SHIFT)
		return -EINVAL;
	mmap_read_lock(mm);
	flux_upf_enter_lazy_mmu_mode();
	for (address = start; nr--; address += PAGE_SIZE) {
		pte_t *pte;
		pte_t old;
		pte_t value;

		/* This backend deliberately disables split page-table locks. */
		spin_lock(&mm->page_table_lock);
		pte = lookup_pte(mm, address);
		if (!pte) {
			error = -EFAULT;
			spin_unlock(&mm->page_table_lock);
			break;
		}
		old = READ_ONCE(*pte);
		if (!pte_read(old)) {
			error = -EFAULT;
			spin_unlock(&mm->page_table_lock);
			break;
		}
		value = __pte((pte_val(old) & ~_PAGE_KEY_MASK) |
			      _PAGE_KEY(key));
		flux_upf_store_pte_at(mm, address, pte, value);
		spin_unlock(&mm->page_table_lock);
	}
	flux_upf_leave_lazy_mmu_mode();
	mmap_read_unlock(mm);
	return error;
}

/*
 * Non-lazy writers are synchronous. These hooks also drain the calling task's
 * lazy batch before a gather may free frames, including forced batch flushes.
 * Root/ASID retirement and native runtime changes remain owner operations.
 */
void flush_tlb_all(void)
{
	flux_upf_flush_lazy_mmu_mode();
	/* Finish lazy revocations before generic MM may release old frames. */
	mb();
}

void flush_tlb_mm(struct mm_struct *mm)
{
	flush_tlb_all();
}

void flux_flush_tlb_gather(struct mm_struct *mm, unsigned long start,
			   unsigned long end)
{
	flush_tlb_all();
}

void flush_tlb_range(struct vm_area_struct *vma, unsigned long start,
		     unsigned long end)
{
	flush_tlb_all();
}

void flush_tlb_page(struct vm_area_struct *vma, unsigned long address)
{
	flux_upf_flush_lazy_mmu_mode();
	/* Non-lazy single-leaf writers already completed their invalidation. */
	mb();
}

void flush_tlb_kernel_vm(void)
{
	flush_tlb_all();
}

void flush_tlb_kernel_range(unsigned long start, unsigned long end)
{
	flush_tlb_all();
}

void __flush_tlb_one(unsigned long address)
{
	flux_upf_local_flush(address);
}
