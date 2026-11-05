// SPDX-License-Identifier: GPL-2.0
/* Linux-owned runtime mappings, prepared once before mm publication. */
#include <linux/init.h>
#include <linux/mm.h>
#include <linux/rmap.h>
#include <linux/sched/mm.h>

#include <asm/rewrite.h>
#include <asm/runtime.h>
#include <asm/mm_probe.h>

#include <uapi/gflux/ops.h>

static struct page *zero_pages[2];

void gflux_runtime_return_target(unsigned int cpu, unsigned long ip)
{
	struct gflux_rodata *header = page_address(current->mm->context.runtime_header);
	BUG_ON(cpu >= ARRAY_SIZE(header->return_ip));
	WRITE_ONCE(header->return_ip[cpu].ip, ip);
}

bool gflux_runtime_shared_page(struct mm_struct *mm, const struct page *page)
{
	return page == zero_pages[0] || page == mm->context.runtime_header;
}

bool gflux_runtime_mapping_allowed(struct mm_struct *mm, const struct page *page, unsigned long addr)
{
	return (addr == 0 && page == zero_pages[0]) ||
		(addr == GFLUX_RUNTIME_HEADER_ADDR && page == mm->context.runtime_header);
}

bool gflux_runtime_exec_page(const struct page *page)
{
	return page == zero_pages[0];
}
static const struct vm_special_mapping zero_mapping = {
	.name = "[gflux-syscall]", .pages = zero_pages,
};
static vm_fault_t header_fault(const struct vm_special_mapping *mapping,
		struct vm_area_struct *vma, struct vm_fault *vmf)
{
	struct page *page = vma->vm_mm->context.runtime_header;
	if (!page || vmf->pgoff)
		return VM_FAULT_SIGBUS;
	get_page(page);
	vmf->page = page;
	return 0;
}

static const struct vm_special_mapping header_mapping = {
	.name = "[backends/linux]", .fault = header_fault,
};

#ifdef CONFIG_GFLUX_SELFTEST
#include "../../../../tests/libos/runtime.c"
#endif

/* Only the freshly allocated, mm-owned header reaches this helper. Keep the
 * same PTE-lock/refcount/RSS/file-rmap publication as Linux insert_page(),
 * without its generic mapping classification: this read-only special VMA
 * has an mm-specific fault callback and must remain reconstructible on fork.
 */
static int runtime_install_page(struct vm_area_struct *vma, struct page *page)
{
	struct mm_struct *mm = vma->vm_mm;
	spinlock_t *ptl;
	pte_t *pte;
	int error = 0;

	flush_dcache_page(page);
	pte = get_locked_pte(mm, GFLUX_RUNTIME_HEADER_ADDR, &ptl);
	if (!pte)
		return -ENOMEM;
	if (!pte_none(ptep_get(pte))) {
		error = -EBUSY;
	} else {
		get_page(page);
		inc_mm_counter(mm, mm_counter_file(page));
		page_add_file_rmap(page, vma, false);
		set_pte_at(mm, GFLUX_RUNTIME_HEADER_ADDR, pte, mk_pte(page, vma->vm_page_prot));
	}
	pte_unmap_unlock(pte, ptl);
	return error;
}

/* Exec and dup_mmap own the unpublished mm and its mmap write lock. The
 * descriptor is inheritable, but has neither anon_vma nor VM_MIXEDMAP:
 * copy_page_range therefore never copies the parent's live return page.
 * Install the owned page before publishing any runnable task.
 */
static int runtime_populate(struct mm_struct *mm, struct vm_area_struct *vma)
{
	struct gflux_rodata *header;
	struct page *page;
	int result;
	u64 stamp;

	mmap_assert_write_locked(mm);
	BUG_ON(mm->context.runtime_header || vma->anon_vma ||
	       (vma->vm_flags & (VM_MIXEDMAP | VM_PFNMAP | VM_WRITE | VM_MAYWRITE)));
#ifdef CONFIG_GFLUX_SELFTEST
	BUG_ON(gflux_user_pte_present(mm, GFLUX_RUNTIME_HEADER_ADDR));
#endif
	stamp = gflux_mm_probe_parent_begin();
	page = alloc_page(GFP_KERNEL | __GFP_ZERO);
	gflux_mm_probe_end(GFLUX_MM_RUNTIME_PAGE, stamp);
	if (!page)
		return -ENOMEM;
	header = page_address(page);
	header->syscall_fast = gflux_syscall_fast;
	header->syscall = gflux_syscall;
	header->syscall_rewrite = gflux_syscall_dispatch;
	header->syscall_sigreturn_nostack = gflux_syscall_sigreturn_nostack;
	mm->context.runtime_header = page;
	/* Backing and VMA are already known; do not redispatch a generic fault
	 * or account this internal construction as a parent minor fault.
	 */
	stamp = gflux_mm_probe_parent_begin();
	result = runtime_install_page(vma, page);
	gflux_mm_probe_end(GFLUX_MM_RUNTIME_PTE, stamp);
	if (!result) {
#ifdef CONFIG_GFLUX_SELFTEST
		runtime_assert_resident(mm, page);
#endif
		if (IS_ENABLED(CONFIG_GFLUX_SELFTEST) && current->mm && mm != current->mm &&
		    current->mm->context.runtime_header) {
			BUG_ON(mm->context.runtime_header == current->mm->context.runtime_header);
			pr_info_once("gflux runtime header isolation passed: fork_private=1 per_cpu_cacheline=1\n");
		}
	} else {
		/* The new mm cannot be published on this failure path. */
		BUG_ON(do_munmap(mm, GFLUX_RUNTIME_HEADER_ADDR, PAGE_SIZE, NULL));
		put_page(mm->context.runtime_header);
		mm->context.runtime_header = NULL;
	}
	return result;
}

int gflux_runtime_fork(struct mm_struct *oldmm, struct mm_struct *mm)
{
	struct vm_area_struct *vma;
	u64 stamp;
	int result;

	mmap_assert_write_locked(mm);
	if (!oldmm->context.runtime_header)
		return 0;
	vma = vma_lookup(mm, GFLUX_RUNTIME_HEADER_ADDR);
	if (!vma || vma->vm_start != GFLUX_RUNTIME_HEADER_ADDR ||
	    vma->vm_end != GFLUX_RUNTIME_HEADER_ADDR + PAGE_SIZE ||
	    !vma_is_special_mapping(vma, &header_mapping))
		return -EINVAL;
	stamp = gflux_mm_probe_parent_begin();
	result = runtime_populate(mm, vma);
	gflux_mm_probe_end(GFLUX_MM_FORK_RUNTIME, stamp);
	return result;
}

static int __init runtime_init(void)
{
	/* Flux's zpoline entry: tag the two-byte syscall's synthetic return
	 * address and enter the existing r3 Linux syscall-ABI dispatcher.
	 */
	static const unsigned char syscall_entry[] = {
		0x48, 0x0f, 0xba, 0x2c, 0x24, 0x3f,
		0xff, 0x24, 0x25, 0x10, 0x00, 0x10, 0x00,
	};
	static const unsigned char sigreturn_entry[] = {
		0xb8, 0x0f, 0x00, 0x00, 0x00,
		0xff, 0x24, 0x25, 0x18, 0x00, 0x10, 0x00,
	};
	struct gflux_rodata *header;
	u8 *zero;

	if (gflux_rewrite_init())
		panic("gflux MPK image admission failed");
	BUILD_BUG_ON(sizeof(*header) != GFLUX_RUNTIME_HEADER_BYTES);
	BUILD_BUG_ON(GFLUX_RUNTIME_HEADER_BYTES != PAGE_SIZE);
	BUILD_BUG_ON(GFLUX_RUNTIME_RESERVED_END < GFLUX_RUNTIME_HEADER_ADDR + GFLUX_RUNTIME_HEADER_BYTES);
	BUILD_BUG_ON(GFLUX_RUNTIME_HEADER_ADDR != 0x100000);
	BUILD_BUG_ON(offsetof(struct gflux_rodata, syscall_rewrite) != 0x10);
	BUILD_BUG_ON(offsetof(struct gflux_rodata, syscall_sigreturn_nostack) != 0x18);
	BUILD_BUG_ON(offsetof(struct gflux_rodata, return_ip) != 64);
	BUILD_BUG_ON(offsetof(struct gflux_rodata, return_operands) +
		     sizeof(header->return_operands) > PAGE_SIZE);
	BUILD_BUG_ON(NR_CPUS > ARRAY_SIZE(header->return_ip));
	BUILD_BUG_ON(GFLUX_REWRITE_SYSCALL_SLOTS + sizeof(syscall_entry) >
		     GFLUX_REWRITE_SIGRETURN_NOSTACK);
	BUILD_BUG_ON(GFLUX_REWRITE_SIGRETURN_NOSTACK + sizeof(sigreturn_entry) > PAGE_SIZE);
	zero_pages[0] = alloc_page(GFP_KERNEL);
	if (!zero_pages[0])
		panic("cannot allocate guest runtime pages");
	zero = page_address(zero_pages[0]);
	memset(zero, 0x90, PAGE_SIZE);
	memcpy(zero + GFLUX_REWRITE_SYSCALL_SLOTS, syscall_entry, sizeof(syscall_entry));
	memcpy(zero + GFLUX_REWRITE_SIGRETURN_NOSTACK, sigreturn_entry, sizeof(sigreturn_entry));
	if (IS_ENABLED(CONFIG_GFLUX_MPK) && !gflux_exec_bytes_safe(zero, PAGE_SIZE))
		panic("gflux rejects unsafe syscall trampoline bytes");
	return 0;
}
arch_initcall(runtime_init);

int gflux_map_runtime(struct mm_struct *mm)
{
	struct vm_area_struct *vma;
	unsigned long flags = VM_READ | VM_MAYREAD | VM_DONTDUMP;
	int error;

	if (mmap_write_lock_killable(mm))
		return -EINTR;
	vma = _install_special_mapping(mm, 0, PAGE_SIZE,
		flags | VM_EXEC | VM_MAYEXEC, &zero_mapping);
	error = PTR_ERR_OR_ZERO(vma);
	if (!error) {
		vma = _install_special_mapping(mm, GFLUX_RUNTIME_HEADER_ADDR, PAGE_SIZE,
			flags, &header_mapping);
		error = PTR_ERR_OR_ZERO(vma);
		if (!error)
			error = runtime_populate(mm, vma);
	}
	mmap_write_unlock(mm);
	/* The final register-free JMP reads this pinned read-only page. Populate
	 * it during exec, never take a demand fault in the committed return tail.
	 * Fork gets its own header page before its first return to App.
	 */
	return error;
}
