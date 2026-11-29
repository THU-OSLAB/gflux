// SPDX-License-Identifier: GPL-2.0
#include <linux/memory.h>
#include <linux/hugetlb.h>
#include <linux/mm.h>
#include <linux/mman.h>
#include <linux/pgtable.h>

#include <gflux/linux/abi.h>
#include <gflux/linux/layout.h>

#include <asm/host_mm.h>
#include <asm/host_ops.h>
#include <asm/mmu.h>
#include <asm/page.h>
#include <asm/processor.h>
#include <asm/smp.h>
#include <asm/tlbflush.h>
#include "../mm.h"

pgd_t swapper_pg_dir[PTRS_PER_PGD];

static const pgprot_t protection_map[16] = {
	[VM_NONE] = PAGE_NONE,
	[VM_READ] = PAGE_READONLY,
	[VM_WRITE] = PAGE_COPY,
	[VM_WRITE | VM_READ] = PAGE_COPY,
	[VM_EXEC] = PAGE_READONLY_EXEC,
	[VM_EXEC | VM_READ] = PAGE_READONLY_EXEC,
	[VM_EXEC | VM_WRITE] = PAGE_COPY_EXEC,
	[VM_EXEC | VM_WRITE | VM_READ] = PAGE_COPY_EXEC,
	[VM_SHARED] = PAGE_NONE,
	[VM_SHARED | VM_READ] = PAGE_READONLY,
	[VM_SHARED | VM_WRITE] = PAGE_SHARED,
	[VM_SHARED | VM_WRITE | VM_READ] = PAGE_SHARED,
	[VM_SHARED | VM_EXEC] = PAGE_READONLY_EXEC,
	[VM_SHARED | VM_EXEC | VM_READ] = PAGE_READONLY_EXEC,
	[VM_SHARED | VM_EXEC | VM_WRITE] = PAGE_SHARED_EXEC,
	[VM_SHARED | VM_EXEC | VM_WRITE | VM_READ] = PAGE_SHARED_EXEC
};
pgprot_t vm_get_page_prot(unsigned long flags)
{
	pgprot_t prot = protection_map[flags &
		(VM_READ | VM_WRITE | VM_EXEC | VM_SHARED)];

	return prot;
}
EXPORT_SYMBOL(vm_get_page_prot);

pgd_t *pgd_alloc(struct mm_struct *mm)
{
	/* Each guest mm owns its complete software page-table tree. */
	return (pgd_t *)get_zeroed_page(GFP_KERNEL);
}

/*
 * Host aliases provide guest uaccess. Kernel vmalloc aliases project init_mm
 * into each host execution mm; the direct map is host-backed.
 */
static pte_t *gflux_walk_user_pte(struct mm_struct *mm, unsigned long addr);

/*
 * TASK_SIZE includes gflux's kernel direct map and vmalloc window.  Neither is
 * SKAS user memory: the direct map is already present in every host mm with
 * while vmalloc aliases are handled explicitly through init_mm.
 */
bool gflux_user_alias_addr_valid(unsigned long addr)
{
	return addr < TASK_SIZE && !virt_addr_valid((void *)addr) &&
	       (addr < VMALLOC_START || addr >= VMALLOC_END);
}

struct gflux_user_alias_state {
	unsigned long addr;
	unsigned long src;
	unsigned int nr;
	int prot;
	bool shared;
};

static int gflux_unalias_user_range(struct mm_struct *mm,
				   unsigned long addr, unsigned int nr)
{
	int proc_key;

	if (!nr)
		return 0;

	proc_key = mm ? READ_ONCE(mm->context.proc_key) : 0;
	if (mm)
		return gflux_host_mm_unalias_pages(proc_key, addr, nr);

	return -EINVAL;
}

/* The guest owns permissions; present clean pages cannot grant hardware
 * writes because the application root does not update the guest dirty bit.
 */
static unsigned int gflux_pte_prot(pte_t pte)
{
	if (!pte_present(pte) || !pte_read(pte))
		return 0;
	if (pte_exec(pte))
		return PROT_READ | PROT_EXEC;
	if (pte_write(pte) && pte_dirty(pte))
		return PROT_READ | PROT_WRITE;
	return PROT_READ;
}

static bool gflux_pte_reduces(pte_t old, pte_t new)
{
	unsigned int prot = gflux_pte_prot(old);

	return prot && (((pte_val(old) ^ pte_val(new)) & GFLUX_PFN_MASK) ||
			(prot & ~gflux_pte_prot(new)));
}

/* A writer advances the epoch under the PTL before making its destructive
 * change, then revokes before unlocking or releasing any backing page.
 */
static u64 gflux_next_pte_epoch(struct mm_struct *mm, unsigned long addr)
{
	if (mm->context.proc_key <= 0 || !atomic_read(&mm->mm_users) ||
	    addr < PAGE_SIZE || addr >= GFLUX_PHYS_BASE ||
	    (addr >= VMALLOC_START && addr < VMALLOC_END))
		return 0;
	return atomic64_inc_return(&mm->context.pte_epoch);
}

static void gflux_revoke_ptes(struct mm_struct *mm, unsigned long addr,
			      unsigned int nr, u64 epoch)
{
	struct gflux_pte_revoke_entry entry = { .va = addr, .nr = nr };
	struct gflux_pte_batch batch = {
		.entries = (unsigned long)&entry,
		.epoch = epoch,
		.count = 1,
		.proc_key = mm->context.proc_key,
	};

	BUG_ON(gflux_host_dev_call_mm(GFLUX_DEV_IO_PTE_REVOKE, &batch));
}

void gflux_revoke_aspace(struct mm_struct *mm)
{
	struct gflux_pte_batch batch = {
		.epoch = atomic64_inc_return(&mm->context.pte_epoch),
		.proc_key = mm->context.proc_key,
	};

	BUG_ON(gflux_host_dev_call_mm(GFLUX_DEV_IO_PTE_REVOKE, &batch));
}

static void gflux_publish_pte(struct vm_area_struct *vma, unsigned long addr,
			      unsigned int nr, pte_t pte, u64 epoch, bool slow)
{
	struct gflux_run_publish *run = &current->thread.publish;
	struct gflux_pte_publish_entry entry = { .va = addr, .nr = nr };
	struct gflux_pte_batch batch = {
		.entries = (unsigned long)&entry,
		.epoch = epoch,
		.count = 1,
		.proc_key = vma->vm_mm->context.proc_key,
	};

	entry.prot = gflux_pte_prot(pte);
	if (!entry.prot || addr < vma->vm_start ||
	    ((unsigned long)nr << PAGE_SHIFT) > vma->vm_end - addr ||
	    !(vma->vm_flags & (VM_READ | VM_WRITE | VM_EXEC)))
		return;
	if (!(vma->vm_flags & VM_EXEC))
		entry.prot &= ~PROT_EXEC;
	if (!(vma->vm_flags & VM_WRITE))
		entry.prot &= ~PROT_WRITE;
	entry.hva = pte_val(pte) & GFLUX_PFN_MASK;
	if (entry.hva < memory_start || entry.hva >= memory_end)
		return;

	if (!slow && nr <= GFLUX_RUN_PUBLISH_MAX_PAGES) {
		unsigned int i;

		if (!run->count) {
			run->proc_key = batch.proc_key;
			run->epoch = epoch;
		}
		if (run->epoch == epoch && run->proc_key == batch.proc_key) {
			for (i = 0; i < run->count; i++) {
				const struct gflux_pte_publish_entry *old = &run->entries[i];

				if (old->va == addr && old->hva == entry.hva &&
				    old->nr == nr && old->prot == entry.prot)
					return;
			}
			if (run->count < ARRAY_SIZE(run->entries)) {
				run->entries[run->count++] = entry;
				return;
			}
		}
	}

	/* A revoke can invalidate either snapshot; faults resnapshot the PTE. */
	gflux_host_dev_call_mm(GFLUX_DEV_IO_PTE_PUBLISH, &batch);
}

void pte_clear(struct mm_struct *mm, unsigned long addr, pte_t *ptep)
{
	pte_t old = READ_ONCE(*ptep);
	u64 epoch = gflux_pte_prot(old) ? gflux_next_pte_epoch(mm, addr) : 0;

	gflux_pte_clear_raw(ptep);
	if (epoch) {
		if (pte_huge(old))
			gflux_revoke_ptes(mm, addr & PMD_MASK, PTRS_PER_PTE, epoch);
		else
			gflux_revoke_ptes(mm, addr & PAGE_MASK, 1, epoch);
	}
	if (pte_present(old))
		munmap_page_for_pte(addr, ptep);
}

void set_ptes(struct mm_struct *mm, unsigned long addr, pte_t *ptep,
	      pte_t pte, unsigned int nr)
{
	pte_t next = pte;
	u64 epoch = 0;
	unsigned int i;
	bool huge = pte_huge(pte);

	for (i = 0; i < nr; i++, next = __pte_next_pfn(next)) {
		pte_t old = READ_ONCE(ptep[i]);

		if (gflux_pte_reduces(old, next)) {
			huge |= pte_huge(old);
			epoch = gflux_next_pte_epoch(mm, addr);
			break;
		}
	}
	next = pte;
	for (i = 0; i < nr; i++, next = __pte_next_pfn(next))
		__set_pte(ptep + i, next);

	if (epoch) {
		if (huge)
			gflux_revoke_ptes(mm, addr & PMD_MASK, PTRS_PER_PTE, epoch);
		else
			gflux_revoke_ptes(mm, addr, nr, epoch);
	}
	if (pte_present(pte))
		mmap_pages_for_ptes(mm, addr, nr, pte);
}

void wrprotect_ptes(struct mm_struct *mm, unsigned long addr, pte_t *ptep,
		    unsigned int nr)
{
	u64 epoch = 0;
	unsigned int i;

	/* This range belongs to the fork parent. Its host aliases are already
	 * read-only under the fork gate; the application root is independent.
	 */
	for (i = 0; i < nr; i++) {
		if (gflux_pte_prot(READ_ONCE(ptep[i])) & PROT_WRITE) {
			epoch = gflux_next_pte_epoch(mm, addr);
			break;
		}
	}
	for (i = 0; i < nr; i++)
		__set_pte(ptep + i, pte_wrprotect(READ_ONCE(ptep[i])));
	if (epoch)
		gflux_revoke_ptes(mm, addr, nr, epoch);
}

void set_pmd_at(struct mm_struct *mm, unsigned long addr, pmd_t *pmdp, pmd_t pmd)
{
	pte_t old = __pte(pmd_val(READ_ONCE(*pmdp)));
	pte_t pte = __pte(pmd_val(pmd));
	u64 epoch = 0;

	addr &= PMD_MASK;
	if (pte_huge(old) && gflux_pte_reduces(old, pte))
		epoch = gflux_next_pte_epoch(mm, addr);
	WRITE_ONCE(*pmdp, pmd);
	if (epoch)
		gflux_revoke_ptes(mm, addr, PTRS_PER_PTE, epoch);
	if (pte_huge(pte) && pte_present(pte))
		mmap_pages_for_ptes(mm, addr, 1, pte);
}

#ifdef CONFIG_TRANSPARENT_HUGEPAGE
pmd_t pmdp_huge_get_and_clear(struct mm_struct *mm, unsigned long addr, pmd_t *pmdp)
{
	pmd_t old = READ_ONCE(*pmdp);
	u64 epoch = gflux_next_pte_epoch(mm, addr);

	/* Collapse can detach a populated base-page table as well as a huge leaf. */
	pmd_clear(pmdp);
	if (epoch)
		gflux_revoke_ptes(mm, addr & PMD_MASK, PTRS_PER_PTE, epoch);
	return old;
}
#endif

static bool gflux_read_user_alias_state(struct mm_struct *mm,
				       unsigned long addr,
				       struct gflux_user_alias_state *state)
{
	struct vm_area_struct *vma;
	pte_t *ptep;
	pte_t pte;

	addr &= PAGE_MASK;
	ptep = gflux_walk_user_pte(mm, addr);
	if (!ptep)
		return false;

	pte = READ_ONCE(*ptep);
	if (!pte_present(pte) || !pte_read(pte))
		return false;

	state->addr = addr;
	state->nr = 1;
	state->prot = PROT_READ;
	if (pte_exec(pte))
		state->prot |= PROT_EXEC;
	if (pte_write(pte) && pte_dirty(pte))
		state->prot |= PROT_WRITE;
	if (pte_huge(pte)) {
		state->addr &= PMD_MASK;
		state->nr = PMD_SIZE / PAGE_SIZE;
	}
	vma = vma_lookup(mm, addr);
	if (!vma)
		return false;
	state->shared = vma->vm_flags & VM_SHARED;
	state->src = (unsigned long)page_address(pte_page(pte));

	return state->src != 0;
}

/* An invalidation may interrupt a batch after a prefix was installed. Resample
 * each affected guest leaf before retrying, including its sharing mode and its
 * offset within a huge page. Never wait for another interval in a signal frame.
 */
static int gflux_revalidate_user_page(struct mm_struct *mm, unsigned long addr,
				     unsigned long src, int prot, bool shared,
				     bool nowait, bool installed)
{
	struct gflux_user_alias_state state;
	unsigned int attempt;
	int ret;

	for (attempt = 0; attempt < 8; attempt++) {
		unsigned long page_src;

		smp_rmb();
		if (!gflux_read_user_alias_state(mm, addr, &state))
			break;

		page_src = state.src + (addr - state.addr);
		if (installed && page_src == src && state.prot == prot &&
		    state.shared == shared)
			return 0;

		src = page_src;
		prot = state.prot;
		shared = state.shared;
		ret = gflux_host_mm_alias_pages(addr, src, 1, prot, shared, nowait);
		if (ret && (ret != -EAGAIN || nowait))
			return ret;
		installed = !ret;
	}

	ret = gflux_unalias_user_range(mm, addr, 1);
	return ret ?: -EAGAIN;
}

static int gflux_install_user_alias_stable(struct mm_struct *mm,
					  unsigned long addr,
					  unsigned long src,
					  unsigned int nr,
					  int prot, bool huge, bool nowait,
					  bool repeat_source, bool shared)
{
	struct gflux_user_alias_state state;
	bool installed, retry = false;
	unsigned int i;
	int ret;

	if (repeat_source)
		ret = gflux_host_mm_alias_repeated_pages(addr, src, nr, prot, shared);
	else
		ret = gflux_host_mm_alias_pages(addr, src, nr, prot, shared, nowait);
	if (ret && (ret != -EAGAIN || nowait))
		return ret;
	installed = !ret;

	if (huge && installed) {
		smp_rmb();
		if (gflux_read_user_alias_state(mm, addr, &state) &&
		    state.addr == addr && state.src == src &&
		    state.nr == nr && state.prot == prot && state.shared == shared)
			return 0;
	}

	for (i = 0; i < nr; i++) {
		unsigned long offset = (unsigned long)i << PAGE_SHIFT;

		ret = gflux_revalidate_user_page(mm, addr + offset,
						src + (repeat_source ? 0 : offset),
						prot, shared, nowait, installed);
		if (ret == -EAGAIN && !nowait)
			retry = true;
		else if (ret)
			return ret;
	}
	/* Finish checking the batch even when one leaf disappeared. */
	return retry ? -EAGAIN : 0;
}

static int __gflux_mmap_pages_for_ptes(struct mm_struct *mm, unsigned long va,
				      unsigned int nr, pte_t pte,
				      pte_t *expected_ptep)
{
	int prot = PROT_READ;
	/*
	 * A gflux task switch does not consume a suspended Linux signal frame on
	 * this CPU thread.  Keep every alias operation nonblocking until
	 * that frame's libc restorer and rt_sigreturn have completed.
	 */
	bool nowait = this_cpu_read(tls_pcpu.host_signal_depth) != 0;

	if (pte_exec(pte))
		prot |= PROT_EXEC;
	if (pte_flags(pte) & _PAGE_RW)
		prot |= PROT_WRITE;

	/*
	 * Kernel vmalloc/module window: alias each VA to the gflux PTE's buddy
	 * page.  This keeps one backing page across host mms and lets a missing
	 * alias be reconstructed lazily by the synchronous-fault handler. Check
	 * this FIRST:
	 * VMALLOC_START..END lies BELOW TASK_SIZE, so the user test below would
	 * otherwise wrongly grab it.
	 */
	if (va >= VMALLOC_START && va < VMALLOC_END) {
		unsigned long src = (unsigned long)page_address(pte_page(pte));

		if (WARN_ON_ONCE(expected_ptep && nr != 1))
			return -EINVAL;
		if (!src)
			return -EFAULT;
		/*
		 * The kmod owns reservation plus installation under its alias
		 * lock. Do not precede it with an independent per-page mmap.
		 * set_ptes supplies consecutive PFNs, so retain its range here;
		 * checked fault repair keeps its single-PTE validation contract.
		 */
		if (expected_ptep)
			return gflux_host_mm_alias_kernel_page_checked(
				va, src, prot, nowait,
				(unsigned long)expected_ptep, pte_val(pte),
				~(u64)0);
		return gflux_host_mm_alias_pages(va, src, nr, prot, false, nowait);
	}

	/*
	 * skas gflux USER memory: alias the user VA to the SAME host page that
	 * backs the gflux buddy page (via its direct-map alias), so there is ONE
	 * physical backing shared with the gflux kernel view. Keeps mm features
	 * (numa/ksm) and host access consistent; a separate anon page diverges.
	 */
	/*
	 * Gate skas user aliasing on mm == current->mm: the alias goes into the
	 * ACTIVE host mm (current's). During fork, copy_pte_range() sets the
	 * CHILD mm's ptes while current is the PARENT -> aliasing here would
	 * corrupt the parent's host mm. The child is aliased lazily when it runs
	 * and faults (gflux_ensure_alias, which passes current->mm).
	 */
	if (mm && gflux_user_alias_addr_valid(va) &&
	    mm == current->mm) {
		if (!pte_read(pte))
			return gflux_unalias_user_range(mm, va, nr);

		unsigned long src = (unsigned long)page_address(pte_page(pte));
		bool huge = pte_huge(pte);

		/*
		 * The host PTE cannot update the gflux PTE's hardware dirty bit.
		 * Keep a clean, writable gflux PTE read-only in the host so its
		 * first write faults through handle_mm_fault(), which marks the
		 * gflux PTE dirty before restoring the writable alias.  In
		 * particular, MADV_FREE depends on this transition to distinguish
		 * pages that userspace touched again from reclaimable lazy-free pages.
		 */
		if (!pte_dirty(pte))
			prot &= ~PROT_WRITE;

		/*
		 * A hugetlb entry lives at the PMD level and covers PMD_SIZE
		 * (2MB = 512 constituent 4K pages, physically contiguous). It is
		 * installed via set_huge_pte_at -> set_pte_at -> here with nr=1,
		 * so expand it to the full 512-page span; va is HPAGE-aligned.
		 */
		if (huge) {
			nr = PMD_SIZE / PAGE_SIZE;
			va &= PMD_MASK;
			src = (unsigned long)page_address(pte_page(pte));
		}

		if (src) {
			/*
			 * Let the kmod create any missing host reservation and install
			 * the alias while holding gflux_alias_pages_lock. A separate raw
			 * host mmap here would expose an ordinary PROT_NONE VMA
			 * before the alias ioctl can acquire that lock, so a concurrent
			 * app-range validator could reject the safe transition.
			 */
			struct vm_area_struct *vma = vma_lookup(mm, va);

			if (!vma)
				return -EAGAIN;
			return gflux_install_user_alias_stable(mm, va, src, nr,
							      prot, huge, nowait, false,
							      vma->vm_flags & VM_SHARED);
		}
		return -EFAULT;
	}

	return 0;
}

static int gflux_mmap_pages_for_ptes(struct mm_struct *mm, unsigned long va,
				    unsigned int nr, pte_t pte)
{
	return __gflux_mmap_pages_for_ptes(mm, va, nr, pte, NULL);
}

void mmap_pages_for_ptes(struct mm_struct *mm, unsigned long va,
			 unsigned int nr, pte_t pte)
{
	struct vm_area_struct *vma;

	/* An absent alias can be repaired by the guest uaccess fault path. */
	gflux_mmap_pages_for_ptes(mm, va, nr, pte);
	if (mm != current->mm || mm->context.proc_key <= 0 ||
	    !gflux_user_alias_addr_valid(va) || !gflux_pte_prot(pte) ||
	    this_cpu_read(tls_pcpu.host_signal_depth))
		return;
	if (pte_huge(pte)) {
		va &= PMD_MASK;
		nr = PTRS_PER_PTE;
	}
	vma = vma_lookup(mm, va);
	if (vma)
		gflux_publish_pte(vma, va, nr, pte, atomic64_read(&mm->context.pte_epoch), false);
}

/*
 * vmalloc owns these empty kernel PTE slots until this call returns. Unlike
 * generic set_ptes(), this interface may span separate folios: validate each
 * page, publish its own PTE, then submit a bounded linear source run.
 * No mapping is deferred past the existing vmap completion point.
 */
int gflux_vmap_pte_range(pte_t *ptep, unsigned long addr, unsigned long end,
		       pgprot_t prot, struct page **pages, int *index)
{
	while (addr < end) {
		struct page *page = pages[*index];
		unsigned int run = 1, i;

		if (WARN_ON(!pte_none(ptep_get(ptep))))
			return -EBUSY;
		if (WARN_ON(!page))
			return -ENOMEM;
		if (WARN_ON(!pfn_valid(page_to_pfn(page))))
			return -EINVAL;

		while (run < 32 && run < ((end - addr) >> PAGE_SHIFT)) {
			struct page *next = pages[*index + run];

			/* Leave an invalid/conflicting slot for the next iteration,
			 * after publishing the same valid prefix as the scalar path.
			 */
			if (!next || !pfn_valid(page_to_pfn(next)) ||
			    page_to_pfn(next) != page_to_pfn(page) + run ||
			    !pte_none(ptep_get(ptep + run)))
				break;
			run++;
		}
		for (i = 0; i < run; i++)
			__set_pte(ptep + i, mk_pte(pages[*index + i], prot));
		mmap_pages_for_ptes(&init_mm, addr, run, mk_pte(page, prot));
		*index += run;
		ptep += run;
		addr += (unsigned long)run << PAGE_SHIFT;
	}
	return 0;
}

/*
 * Ensure the host alias exists for a faulting user address. handle_mm_fault
 * only calls mmap_pages_for_ptes() via set_ptes() when it installs a NEW pte.
 * A fork child inherits the host alias snapshot taken before gflux dup_mmap(),
 * but an alias installed in the parent after that snapshot can still be absent
 * while the child's gflux PTE is already PRESENT.  In that case a read fault
 * resolves in handle_mm_fault without touching set_ptes.  Walk the gflux PTE
 * here and install the missing alias explicitly.
 */
static pmd_t *gflux_walk_user_pmd(struct mm_struct *mm, unsigned long addr)
{
	pgd_t *pgd;
	p4d_t *p4d;
	pud_t *pud;

	pgd = pgd_offset(mm, addr);
	if (pgd_none(*pgd))
		return NULL;
	p4d = p4d_offset(pgd, addr);
	if (p4d_none(*p4d))
		return NULL;
	pud = pud_offset(p4d, addr);
	if (pud_none(*pud))
		return NULL;
	return pmd_offset(pud, addr);
}

static pte_t *gflux_walk_user_pte(struct mm_struct *mm, unsigned long addr)
{
	pmd_t *pmd = gflux_walk_user_pmd(mm, addr);

	if (!pmd || pmd_none(*pmd) || !pmd_present(*pmd))
		return NULL;
	/* A hugetlb pmd is itself the leaf entry (no pte table below it). */
	if (pmd_leaf(*pmd))
		return (pte_t *)pmd;
	return pte_offset_kernel(pmd, addr);
}

/* Fault completion may see an already present guest PTE (e.g. after fork).
 * Snapshot the PTE and epoch under its PTL, but do not hold it during GUP.
 */
void gflux_publish_fault(struct vm_area_struct *vma, unsigned long addr, bool slow)
{
	struct mm_struct *mm = vma->vm_mm;
	pmd_t *pmdp;
	pte_t *ptep, pte;
	spinlock_t *ptl;
	u64 epoch;
	unsigned int nr = 1;

	if (is_vm_hugetlb_page(vma)) {
		struct hstate *h = hstate_vma(vma);
		unsigned long size = huge_page_size(h);

		addr &= huge_page_mask(h);
		hugetlb_vma_lock_read(vma);
		ptep = hugetlb_walk(vma, addr, size);
		if (ptep) {
			ptl = huge_pte_lock(h, mm, ptep);
			pte = huge_ptep_get(mm, addr, ptep);
			epoch = atomic64_read(&mm->context.pte_epoch);
			spin_unlock(ptl);
		}
		hugetlb_vma_unlock_read(vma);
		if (ptep)
			gflux_publish_pte(vma, addr, size >> PAGE_SHIFT, pte, epoch, slow);
		return;
	}

	addr &= PAGE_MASK;
	pmdp = gflux_walk_user_pmd(mm, addr);
	if (!pmdp)
		return;
	if (pmd_leaf(READ_ONCE(*pmdp))) {
		ptl = pmd_lock(mm, pmdp);
		pte = __pte(pmd_val(READ_ONCE(*pmdp)));
		epoch = atomic64_read(&mm->context.pte_epoch);
		spin_unlock(ptl);
		if (pte_huge(pte))
			gflux_publish_pte(vma, addr & PMD_MASK, PTRS_PER_PTE, pte, epoch, slow);
		return;
	}
	ptep = pte_offset_map_lock(mm, pmdp, addr, &ptl);
	if (!ptep)
		return;
	pte = READ_ONCE(*ptep);
	epoch = atomic64_read(&mm->context.pte_epoch);
	pte_unmap_unlock(ptep, ptl);
	gflux_publish_pte(vma, addr, nr, pte, epoch, slow);
}

/* Is the application pte for addr already present (before handle_mm_fault)? */
bool gflux_user_pte_present(struct mm_struct *mm, unsigned long addr)
{
	pte_t *ptep;

	if (!(mm &&
	      gflux_user_alias_addr_valid(addr)))
		return false;
	ptep = gflux_walk_user_pte(mm, addr & PAGE_MASK);
	return ptep && pte_present(*ptep);
}

/*
 * A fault can only repair permissions already granted by the Linux PTE.
 * Revalidate source and permissions after installation before retrying the
 * faulting instruction.
 */
static bool gflux_repair_present_user_alias(struct mm_struct *mm,
					   unsigned long addr, bool nowait,
					   unsigned int fault_flags)
{
	struct gflux_user_alias_state before, after;
	int ret;

	if (!mm || mm != current->mm ||
	    !gflux_user_alias_addr_valid(addr) ||
	    !gflux_read_user_alias_state(mm, addr, &before))
		return false;
	if (((fault_flags & FAULT_FLAG_WRITE) && !(before.prot & PROT_WRITE)) ||
	    ((fault_flags & FAULT_FLAG_INSTRUCTION) && !(before.prot & PROT_EXEC)))
		return false;
	ret = gflux_install_user_alias_stable(mm, before.addr, before.src,
					    before.nr, before.prot, before.nr > 1,
					    nowait, false, before.shared);
	if (ret)
		return false;
	if (!gflux_read_user_alias_state(mm, addr, &after) ||
	    before.addr != after.addr || before.src != after.src ||
	    before.nr != after.nr || before.prot != after.prot ||
	    before.shared != after.shared)
		return false;
	return true;
}

bool gflux_repair_present_user_alias_atomic(struct mm_struct *mm,
					   unsigned long addr, unsigned int flags)
{
	bool repaired;

	/* A signal must defer on contention, including an interrupted MM writer. */
	if (!mm || !mmap_read_trylock(mm))
		return false;
	repaired = gflux_repair_present_user_alias(mm, addr, true, flags);
	mmap_read_unlock(mm);
	return repaired;
}

bool gflux_repair_present_user_alias_locked(struct mm_struct *mm,
					   unsigned long addr)
{
	return gflux_repair_present_user_alias(mm, addr, false, 0);
}

void gflux_ensure_alias(struct mm_struct *mm, unsigned long addr)
{
	pte_t *ptep;

	if (!(mm &&
	      gflux_user_alias_addr_valid(addr)))
		return;
	addr &= PAGE_MASK;
	ptep = gflux_walk_user_pte(mm, addr);
	if (ptep && pte_present(*ptep))
		gflux_mmap_pages_for_ptes(mm, addr, 1, *ptep);
}

/*
 * Recreate a dynamic kernel-vmalloc alias in the active host mm.  Multiproc
 * host address spaces inherit boot-time kernel mappings, but a vmalloc made
 * later by a user task (for example a BPF program) initially exists only in
 * that task's host mm.  Host threads can subsequently run in proc0, so a
 * synchronous host fault must install the same gflux-PTE-backed page there.
 */
int gflux_ensure_kernel_vmalloc_alias(unsigned long addr, bool write)
{
	pte_t *ptep;
	pte_t pte;

	if (addr < VMALLOC_START || addr >= VMALLOC_END)
		return -EINVAL;
	addr &= PAGE_MASK;
	ptep = gflux_walk_user_pte(&init_mm, addr);
	if (!ptep)
		return -ENOENT;
	pte = READ_ONCE(*ptep);
	if (!pte_present(pte))
		return -ENOENT;
	/* Do not turn a genuine gflux read-only mapping into a writable alias. */
	if (write && !(pte_flags(pte) & _PAGE_RW))
		return -EACCES;

	return __gflux_mmap_pages_for_ptes(&init_mm, addr, 1, pte, ptep);
}

void munmap_page_for_pte(unsigned long addr, pte_t *ptep)
{
	if (addr >= VMALLOC_START && addr < VMALLOC_END)
		BUG_ON(gflux_host_mm_unalias_kernel_pages(addr & PAGE_MASK, 1));
}

/*
 * Retire bounded gflux-PTE groups before revoking every host-mm projection.
 * vmalloc retains backing pages until this call returns. The host operation
 * completes its TLB invalidation before releasing the corresponding pins.
 */
void gflux_vunmap_pte_range(pte_t *ptep, unsigned long addr, unsigned long end)
{
	while (addr < end) {
		unsigned int nr = min_t(unsigned long, 32,
					    (end - addr) >> PAGE_SHIFT);
		unsigned long first = 0, last = 0;
		unsigned int i;

		for (i = 0; i < nr; i++) {
			unsigned long va = addr + (unsigned long)i * PAGE_SIZE;
			pte_t old = gflux_pte_clear_raw(ptep + i);

			WARN_ON(!pte_none(old) && !pte_present(old));
			if (pte_present(old) &&
			    va >= VMALLOC_START && va < VMALLOC_END) {
				if (!last)
					first = va;
				last = va + PAGE_SIZE;
			}
		}
		if (last)
			BUG_ON(gflux_host_mm_unalias_kernel_pages(first,
						(last - first) >> PAGE_SHIFT));
		ptep += nr;
		addr += (unsigned long)nr << PAGE_SHIFT;
	}
}

void flush_tlb_all(void)
{
}

/*
 * Linux TLB flushes retire the guest uaccess aliases. Application leaves
 * are revoked synchronously by the PTE writers before backing reuse.
 */
void flush_tlb_range(struct vm_area_struct *vma, unsigned long start,
		     unsigned long end)
{
	gflux_flush_tlb_gather(vma->vm_mm, start & PAGE_MASK, PAGE_ALIGN(end));
}

void flush_tlb_mm(struct mm_struct *mm)
{
	struct vm_area_struct *vma;
	VMA_ITERATOR(vmi, mm, 0);

	if (!mm)
		return;
	/*
	 * arch_exit_mmap() revokes each VMA before page release. An exiting mm
	 * must not be walked again; live inactive mms still need revocation.
	 */
	if (!atomic_read(&mm->mm_users))
		return;
	for_each_vma(vmi, vma)
		gflux_flush_tlb_gather(mm, vma->vm_start, vma->vm_end);
}

void flush_tlb_page(struct vm_area_struct *vma, unsigned long address)
{
	if (vma)
		flush_tlb_range(vma, address, address + PAGE_SIZE);
}

void flush_tlb_kernel_vm(void)
{
}

void flush_tlb_kernel_range(unsigned long start, unsigned long end)
{
}

void __flush_tlb_one(unsigned long addr)
{
}

void gflux_flush_tlb_gather(struct mm_struct *mm, unsigned long start,
			   unsigned long end)
{
	if (!mm || mm->context.proc_key <= 0 || start >= end)
		return;
	end = min_t(unsigned long, end, TASK_SIZE);
	while (start < end) {
		unsigned long pages = min_t(unsigned long,
					    (end - start) >> PAGE_SHIFT, 1UL << 20);
		int ret;

		if (!pages)
			break;
		ret = gflux_host_mm_unalias_pages(mm->context.proc_key, start, pages);
		/* The guest cannot reuse the page until the host alias is gone. */
		if (WARN_ON_ONCE(ret))
			BUG();
		start += pages << PAGE_SHIFT;
	}
}
