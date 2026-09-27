// SPDX-License-Identifier: GPL-2.0
/* Immutable runtime backing belongs to Linux, not an inherited host VMA. */
#include <linux/init.h>
#include <linux/mm.h>
#include <linux/sched/mm.h>

#include <asm/rewrite.h>
#include <asm/runtime.h>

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
		(addr == GFLUX_RODATA_ADDR && page == mm->context.runtime_header);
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
	.name = "[gflux-runtime]", .fault = header_fault,
};

int gflux_runtime_prepare(struct mm_struct *mm)
{
	struct gflux_rodata *header;
	struct vm_area_struct *vma;
	struct page *page;
	long result;

	if (mmap_write_lock_killable(mm))
		return -EINTR;
	if (mm->context.runtime_header) {
		mmap_write_unlock(mm);
		return 0;
	}
	page = alloc_page(GFP_KERNEL | __GFP_ZERO);
	if (!page) {
		mmap_write_unlock(mm);
		return -ENOMEM;
	}
	header = page_address(page);
	header->syscall_fast = gflux_syscall_fast;
	header->syscall = gflux_syscall;
	header->syscall_rewrite = gflux_syscall_dispatch;
	header->syscall_sigreturn_nostack = gflux_syscall_sigreturn_nostack;
	mm->context.runtime_header = page;
	/* A fork must install a fresh page, not inherit its parent's live IPs.
	 * Threads sharing an mm intentionally share its per-CPU cacheline slots.
	 */
	vma = _install_special_mapping(mm, GFLUX_RODATA_ADDR, PAGE_SIZE,
		VM_READ | VM_MAYREAD | VM_DONTDUMP | VM_DONTCOPY, &header_mapping);
	result = PTR_ERR_OR_ZERO(vma);
	if (result) {
		mm->context.runtime_header = NULL;
		put_page(page);
		mmap_write_unlock(mm);
		return result;
	}
	/* The backing page is already allocated and owned by this mm. Insert it
	 * through Linux's normal refcount/rmap/PTE API instead of making remote
	 * GUP fault the same page in and then dropping its transient GUP ref.
	 * Keep mmap write lock until resident, including for an unborn child.
	 * VM_DONTCOPY still forces a fresh private header on every fork.
	 */
	result = vm_insert_page(vma, GFLUX_RODATA_ADDR, page);
	if (!result) {
		if (IS_ENABLED(CONFIG_GFLUX_SELFTEST) && current->mm && mm != current->mm &&
		    current->mm->context.runtime_header) {
			BUG_ON(mm->context.runtime_header == current->mm->context.runtime_header);
			pr_info_once("gflux runtime header isolation passed: fork_private=1 per_cpu_cacheline=1\n");
		}
	} else {
		/* Do not publish a half-prepared header to another CLONE_VM task. */
		BUG_ON(do_munmap(mm, GFLUX_RODATA_ADDR, PAGE_SIZE, NULL));
		put_page(mm->context.runtime_header);
		mm->context.runtime_header = NULL;
	}
	mmap_write_unlock(mm);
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
	BUILD_BUG_ON(sizeof(*header) != PAGE_SIZE);
	BUILD_BUG_ON(GFLUX_RODATA_ADDR != 0x100000);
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
	mmap_write_unlock(mm);
	/* The final register-free JMP reads this pinned read-only page. Populate
	 * it during exec, never take a demand fault in the committed return tail.
	 * Fork gets its own header page before its first return to App.
	 */
	return error ?: gflux_runtime_prepare(mm);
}
