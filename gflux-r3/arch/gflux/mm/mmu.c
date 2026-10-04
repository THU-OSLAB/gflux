// SPDX-License-Identifier: GPL-2.0
#include <linux/memory.h>
#include <linux/mm.h>
#include <linux/mman.h>
#include <linux/pgtable.h>
#include <linux/swap.h>
#include <linux/swapops.h>

#include <asm/fault_stats.h>
#include <asm/mmu.h>
#include <asm/mm_probe.h>
#include <asm/exec_image.h>
#include <asm/page.h>
#include <asm/processor.h>
#include <asm/smp.h>
#include <asm/tlbflush.h>
#include <asm/xol.h>
#include <asm/platform.h>
#include <asm/aspace.h>
#include <asm/rewrite.h>
#include <asm/runtime.h>
#include <asm/vdso.h>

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

	if (gflux_xol_required(flags))
		prot = __pgprot(pgprot_val(prot) | _PAGE_XOL | _PAGE_NX);
	return prot;
}
EXPORT_SYMBOL(vm_get_page_prot);

pgd_t *pgd_alloc(struct mm_struct *mm)
{
	pgd_t *root = gflux_pt_alloc_reclaim(mm, 4);

	if (root)
		memcpy(root + USER_PTRS_PER_PGD, init_mm.pgd + USER_PTRS_PER_PGD,
		       (PTRS_PER_PGD - USER_PTRS_PER_PGD) * sizeof(*root));
	return root;
}

static pte_t *gflux_walk_user_pte(struct mm_struct *mm, unsigned long addr);

/* A fork may reuse an already admitted ordinary read-only App mapping.
 * Only hardware A/D bookkeeping may differ; new PFNs, permissions, keys,
 * UFFD, XOL, cache attributes and huge entries require full admission.
 */
static bool fork_pte_matches(pte_t parent, pte_t child)
{
	const unsigned long required = _PAGE_PRESENT | _PAGE_USER | _PAGE_APP_KEY;
	const unsigned long allowed = required | GFLUX_PFN_MASK | _PAGE_EXEC |
		_PAGE_NX | _PAGE_ACCESSED | _PAGE_DIRTY;
	unsigned long value = pte_val(parent);

	return (value & required) == required && !(value & ~allowed) &&
		!!(value & _PAGE_EXEC) != !!(value & _PAGE_NX) &&
		!((value ^ pte_val(child)) & ~(_PAGE_ACCESSED | _PAGE_DIRTY));
}

static struct mm_struct *fork_source(struct mm_struct *mm, unsigned long addr, pte_t old)
{
	struct mm_struct *source;

	if (!mm || pte_present(old) || addr >= TASK_SIZE)
		return NULL;
	source = READ_ONCE(mm->context.exec_fork_source);
	if (!source || READ_ONCE(source->context.rewrite_quarantined) ||
	    READ_ONCE(mm->context.rewrite_quarantined))
		return NULL;
	/* The generic copier holds the source PTL; the begin/end transaction
	 * keeps its byte admission stable across the complete fork snapshot.
	 * Never cache this leaf pointer beyond this individual publication.
	 */
	lockdep_assert_held(&source->context.host_rewrite_mutex);
	mmap_assert_write_locked(source);
	return source;
}

static bool fork_pte_admitted(struct mm_struct *mm, unsigned long addr,
			      pte_t old, pte_t pte)
{
	struct mm_struct *source = fork_source(mm, addr, old);
	pte_t *parent;

	if (!source)
		return false;
	parent = gflux_walk_user_pte(source, addr);
	return parent && fork_pte_matches(READ_ONCE(*parent), pte);
}

/* The generic fork copier already has the source leaf under its PTL. Reuse
 * that explicit provenance for one publication, never cache a leaf pointer.
 * Source ownership/VA follow from copy_pte_range's locked walk, just as its
 * COW/rmap operations do. Validate the destination slot and the same exact
 * source/child admission bits; do not repeat a source ownership lookup.
 */
void gflux_copy_pte(struct mm_struct *mm, struct mm_struct *source,
		    unsigned long addr, pte_t *destination, pte_t *parent, pte_t pte)
{
	u64 stamp = 0;

	gflux_mm_probe_copy_pte();
#ifdef CONFIG_GFLUX_MM_PROBE_PTE
	stamp = gflux_mm_probe_begin();
#endif
	if (source && source == fork_source(mm, addr, READ_ONCE(*destination))) {
		if (fork_pte_matches(READ_ONCE(*parent), pte)) {
			gflux_pt_check_mapping(mm, addr, destination, 1);
			__set_pte(destination, pte);
			gflux_mm_probe_end(GFLUX_MM_FORK_PTE, stamp);
			return;
		}
	}
	/* New PFNs, writable/shared/special entries retain full admission. */
	set_pte_at(mm, addr, destination, pte);
}

static bool admitted_exec_copy(pte_t old, pte_t next)
{
	return pte_present(old) && pte_exec(old) &&
		!(pte_val(old) & (_PAGE_XOL | _PAGE_RW)) && pte_pfn(old) == pte_pfn(next);
}

pte_t gflux_filter_exec_pte(struct mm_struct *mm, unsigned long addr,
			   pte_t old, pte_t pte)
{
	struct mm_struct *source;
	const struct gflux_exec_policy *policy;
	pte_t *parent;

	if (!mm || mm == &init_mm || !gflux_user_alias_addr_valid(addr) ||
	    (pte_val(pte) & _PAGE_XOL))
		return pte;
	if (pte_write(pte))
		goto xol;
	/* Check task ownership before even loading the stack-owned policy: a
	 * different task in this mm must not race its withdrawal/freeing.
	 */
	if (mm == current->mm && READ_ONCE(mm->context.exec_publish) &&
	    gflux_rewrite_owned_range(addr, addr + PAGE_SIZE) &&
	    (policy = smp_load_acquire(&mm->context.exec_publish)) &&
	    addr >= policy->start && addr < policy->end) {
		/* Mixed admission is base-page granular. Never certify a huge
		 * leaf using only its first base page's decision.
		 */
		if (policy->xol && (pte_huge(pte) ||
		    test_bit((addr - policy->start) >> PAGE_SHIFT, policy->xol)))
			goto xol;
		return pte;
	}
	if (gflux_runtime_exec_page(pte_page(pte)) || gflux_vdso_exec_page(pte_page(pte)) ||
	    gflux_exec_image_admitted(pte_page(pte), addr) ||
	    admitted_exec_copy(old, pte))
		return pte;
	/* fork may copy admission only for the same VA/PFN while its source
	 * rewrite mutex and page-table lock protect the inherited instruction.
	 */
	source = READ_ONCE(mm->context.exec_fork_source);
	if (source) {
		parent = gflux_walk_user_pte(source, addr);
		if (parent && admitted_exec_copy(READ_ONCE(*parent), pte))
			return pte;
	}
xol:
	/* A new physical page is not certified by its VMA's VM_EXEC bit. This
	 * covers file truncation/refault, userfaultfd fills and page replacement.
	 * Keep it NX and execute checked instruction snapshots through XOL.
	 */
	return __pte(pte_val(pte) | _PAGE_XOL);
}

bool gflux_user_alias_addr_valid(unsigned long addr)
{
	return addr < TASK_SIZE;
}

static pte_t prepare_pte(struct mm_struct *mm, unsigned long addr,
			pte_t old, pte_t pte, bool migration_admitted)
{
	unsigned long value = pte_val(pte), physical = value & GFLUX_PFN_MASK;
	bool app = mm != &init_mm && addr < TASK_SIZE;
	bool shared;

	if (!pte_present(pte)) {
		BUG_ON(value & (_PAGE_UFFD_WP | _PAGE_EXEC));
		BUG_ON((value & _PAGE_SWP_EXEC_ADMITTED) &&
		       !is_migration_entry(pte_to_swp_entry(pte)));
		return pte;
	}
	if (physical < memory_start || physical >= memory_end) {
		/* Device PFNs are a separate admission class, never anonymous RAM.
		 * UC, NX, Flux-key and vmalloc-only; no user or huge MMIO mappings.
		 */
		BUG_ON(mm != &init_mm || addr < VMALLOC_START || addr >= VMALLOC_END ||
		       !gflux_mmio_pfn_allowed(physical));
		BUG_ON(value & ~(GFLUX_PFN_MASK | _PAGE_PRESENT | _PAGE_RW |
			_PAGE_USER | _PAGE_ACCESSED | _PAGE_DIRTY | _PAGE_NX |
			_PAGE_PCD | _PAGE_PWT));
		BUG_ON((value & (_PAGE_PRESENT | _PAGE_NX | _PAGE_PCD | _PAGE_PWT)) !=
		       (_PAGE_PRESENT | _PAGE_NX | _PAGE_PCD | _PAGE_PWT));
		return __pte(value | _PAGE_USER);
	}
	BUG_ON(value & ~(GFLUX_PFN_MASK | _PAGE_NX | _PAGE_PKEY_MASK |
		_PAGE_PRESENT | _PAGE_RW | _PAGE_USER | _PAGE_ACCESSED | _PAGE_DIRTY |
		_PAGE_PROTNONE | _PAGE_XOL | _PAGE_UFFD_WP | _PAGE_EXEC | _PAGE_PSE));
	BUG_ON((value & (_PAGE_PRESENT | _PAGE_PROTNONE)) ==
	       (_PAGE_PRESENT | _PAGE_PROTNONE));
	BUG_ON(physical < memory_start || physical >= memory_end);
	if (pte_huge(pte))
		BUG_ON((physical & ~PMD_MASK) || (addr & ~PMD_MASK) ||
		       physical + PMD_SIZE > memory_end ||
		       (app && gflux_pt_overlaps(physical, PMD_SIZE)));
	BUG_ON(app && (gflux_pt_frame(physical) ||
		       (!gflux_range_valid(addr, PAGE_SIZE) &&
			!gflux_runtime_mapping_allowed(mm, pte_page(pte), addr))));
	if (IS_ENABLED(CONFIG_GFLUX_MPK) && app && pte_exec(pte) &&
	    !migration_admitted)
		pte = gflux_filter_exec_pte(mm, addr, old, pte);
	value = pte_val(pte);
	shared = app && (gflux_runtime_shared_page(mm, pte_page(pte)) ||
			 gflux_vdso_shared_page(pte_page(pte)));
	BUG_ON(shared && (value & _PAGE_RW));
	value &= ~_PAGE_PKEY_MASK;
	if (app && !(READ_ONCE(mm->context.rewrite_quarantined) &&
		     gflux_rewrite_range_busy(mm, addr, addr + PAGE_SIZE)))
		value |= shared ? _PAGE_SHARED_KEY : _PAGE_APP_KEY;
	if (!(value & _PAGE_EXEC) || (value & _PAGE_XOL))
		value |= _PAGE_NX;
	else
		value &= ~_PAGE_NX;
	BUG_ON(app && (value & _PAGE_RW) && !(value & _PAGE_NX));
	/* R3 itself executes at CPL3: kernel tables also require U/S=1.
	 * PKRU, not the U/S bit, separates Flux/App/Shared domains.
	 */
	if (value & _PAGE_PRESENT)
		value |= _PAGE_USER;
	return __pte(value);
}

pte_t gflux_prepare_pte(struct mm_struct *mm, unsigned long addr,
			pte_t old, pte_t pte)
{
	u64 stamp = 0;

#ifdef CONFIG_GFLUX_MM_PROBE_PTE
	if (mm && READ_ONCE(mm->context.exec_fork_source))
		stamp = gflux_mm_probe_begin();
#endif
	if (!fork_pte_admitted(mm, addr, old, pte))
		pte = prepare_pte(mm, addr, old, pte, false);
	gflux_mm_probe_end(GFLUX_MM_FORK_PTE, stamp);
	return pte;
}

/* A migration token belongs to this individual PTE, not the VMA or PFN.
 * Bit 9 is outside both swap type and offset; it must never certify swap-in,
 * a writable mapping, a huge page, or a later replacement at the same VA.
 */
static bool migration_exec_pte(pte_t pte)
{
	const unsigned long required = _PAGE_PRESENT | _PAGE_USER | _PAGE_APP_KEY |
		_PAGE_EXEC;
	const unsigned long allowed = required | GFLUX_PFN_MASK |
		_PAGE_ACCESSED | _PAGE_DIRTY;

	return (pte_val(pte) & required) == required &&
		!(pte_val(pte) & ~allowed);
}

static bool migration_exec_vma(struct vm_area_struct *vma)
{
	return vma->vm_mm != &init_mm &&
		(vma->vm_flags & (VM_EXEC | VM_WRITE | VM_SHARED)) == VM_EXEC &&
		!READ_ONCE(vma->vm_mm->context.rewrite_quarantined);
}

pte_t gflux_migration_entry(struct vm_area_struct *vma, struct folio *folio,
			    pte_t old, pte_t entry)
{
	swp_entry_t swp;

	if (!IS_ENABLED(CONFIG_GFLUX_MPK) || !migration_exec_vma(vma) ||
	    !migration_exec_pte(old) || !folio_test_locked(folio) ||
	    !folio_test_anon(folio) || folio_test_large(folio) ||
	    folio_is_zone_device(folio) || pte_pfn(old) != folio_pfn(folio) ||
	    pte_present(entry) || pte_swp_uffd_wp(entry))
		return entry;
	swp = pte_to_swp_entry(entry);
	if (!is_migration_entry(swp) || is_writable_migration_entry(swp) ||
	    swp_offset_pfn(swp) != folio_pfn(folio))
		return entry;
	return __pte(pte_val(entry) | _PAGE_SWP_EXEC_ADMITTED);
}

static bool migration_exec_admitted(struct vm_area_struct *vma, pte_t old,
				   pte_t pte, struct folio *src, struct folio *dst)
{
	swp_entry_t swp;

	if (!IS_ENABLED(CONFIG_GFLUX_MPK) || !migration_exec_vma(vma) ||
	    pte_present(old) || !(pte_val(old) & _PAGE_SWP_EXEC_ADMITTED) ||
	    pte_swp_uffd_wp(old) || !migration_exec_pte(pte) ||
	    !folio_test_locked(src) || !folio_test_locked(dst) ||
	    !folio_test_anon(src) || !folio_test_anon(dst) ||
	    folio_test_large(src) || folio_test_large(dst) ||
	    folio_is_zone_device(src) || folio_is_zone_device(dst) ||
	    pte_pfn(pte) != folio_pfn(dst))
		return false;
	swp = pte_to_swp_entry(old);
	if (!is_migration_entry(swp) || is_writable_migration_entry(swp) ||
	    swp_offset_pfn(swp) != folio_pfn(src))
		return false;
	/* Linux holds both folios and the leaf PTL until publication. The
	 * source is still alive, all its mappings have migration entries, and
	 * migration's pin/refcount checks exclude outstanding writable pins.
	 * Failed migration may restore src itself. Never trust VMA_EXEC alone.
	 */
	return !memcmp(folio_address(src), folio_address(dst), PAGE_SIZE);
}

void gflux_restore_migration_pte(struct vm_area_struct *vma, unsigned long addr,
		pte_t *ptep, pte_t old, pte_t pte, struct folio *src, struct folio *dst)
{
	struct mm_struct *mm = vma->vm_mm;

	gflux_pt_check_mapping(mm, addr, ptep, 1);
	BUG_ON(!pte_same(READ_ONCE(*ptep), old));
	pte = prepare_pte(mm, addr, old, pte,
			  migration_exec_admitted(vma, old, pte, src, dst));
	__set_pte(ptep, pte);
}

static pte_t *gflux_walk_user_pte(struct mm_struct *mm, unsigned long addr)
{
	pgd_t *pgd;
	p4d_t *p4d;
	pud_t *pud;
	pmd_t *pmd;

	pgd = pgd_offset(mm, addr);
	if (pgd_none(*pgd))
		return NULL;
	p4d = p4d_offset(pgd, addr);
	if (p4d_none(*p4d))
		return NULL;
	pud = pud_offset(p4d, addr);
	if (pud_none(*pud))
		return NULL;
	pmd = pmd_offset(pud, addr);
	if (pmd_none(*pmd) || !pmd_present(*pmd))
		return NULL;
	/* A hugetlb pmd is itself the leaf entry (no pte table below it). */
	if (pmd_leaf(*pmd))
		return (pte_t *)pmd;
	return pte_offset_kernel(pmd, addr);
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

bool gflux_user_pte_xol(struct mm_struct *mm, unsigned long addr)
{
	pte_t *ptep = gflux_walk_user_pte(mm, addr);
	pte_t pte;

	if (!ptep)
		return false;
	pte = READ_ONCE(*ptep);
	return pte_present(pte) && (pte_val(pte) & _PAGE_XOL);
}

bool gflux_user_pte_uffd_wp(struct mm_struct *mm, unsigned long addr)
{
#ifdef CONFIG_HAVE_ARCH_USERFAULTFD_WP
	pte_t *ptep;
	pte_t pte;

	if (!(mm &&
	      gflux_user_alias_addr_valid(addr)))
		return false;
	ptep = gflux_walk_user_pte(mm, addr & PAGE_MASK);
	if (!ptep)
		return false;
	pte = READ_ONCE(*ptep);
	return pte_present(pte) && pte_uffd_wp(pte);
#else
	return false;
#endif
}

void flush_tlb_all(void)
{
	BUG_ON(gflux_aspace_invalidate(&init_mm, 0, ULONG_MAX & PAGE_MASK));
}

void flush_tlb_range(struct vm_area_struct *vma, unsigned long start,
		     unsigned long end)
{
	gflux_flush_tlb_gather(vma->vm_mm, start & PAGE_MASK, PAGE_ALIGN(end));
}

void flush_tlb_mm(struct mm_struct *mm)
{
	BUG_ON(gflux_aspace_invalidate(mm, 0, TASK_SIZE));
}

void flush_tlb_page(struct vm_area_struct *vma, unsigned long address)
{
	if (vma)
		flush_tlb_range(vma, address, address + PAGE_SIZE);
}

void flush_tlb_kernel_vm(void)
{
	flush_tlb_all();
}

void flush_tlb_kernel_range(unsigned long start, unsigned long end)
{
	BUG_ON(gflux_aspace_invalidate(&init_mm, start, end));
}

void __flush_tlb_one(unsigned long addr)
{
	flush_tlb_kernel_range(addr & PAGE_MASK, (addr & PAGE_MASK) + PAGE_SIZE);
}

void gflux_flush_tlb_gather(struct mm_struct *mm, unsigned long start,
			   unsigned long end)
{
	BUG_ON(gflux_aspace_invalidate(mm, start, end));
}
