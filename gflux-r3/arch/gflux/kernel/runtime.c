// SPDX-License-Identifier: GPL-2.0
/* Immutable runtime backing belongs to Linux, not an inherited host VMA. */
#include <linux/init.h>
#include <linux/mm.h>
#include <asm/rewrite.h>
#include <asm/runtime.h>
#include <uapi/asm/gflux_ops.h>

static struct page *zero_pages[2], *header_pages[2];

bool gflux_runtime_shared_page(const struct page *page)
{
	return page == zero_pages[0] || page == header_pages[0];
}

bool gflux_runtime_mapping_allowed(const struct page *page, unsigned long addr)
{
	return (addr == 0 && page == zero_pages[0]) ||
		(addr == GFLUX_RODATA_ADDR && page == header_pages[0]);
}

bool gflux_runtime_exec_page(const struct page *page)
{
	return page == zero_pages[0];
}
static const struct vm_special_mapping zero_mapping = {
	.name = "[gflux-syscall]", .pages = zero_pages,
};
static const struct vm_special_mapping header_mapping = {
	.name = "[gflux-runtime]", .pages = header_pages,
};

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
	BUILD_BUG_ON(GFLUX_REWRITE_SYSCALL_SLOTS + sizeof(syscall_entry) >
		     GFLUX_REWRITE_SIGRETURN_NOSTACK);
	BUILD_BUG_ON(GFLUX_REWRITE_SIGRETURN_NOSTACK + sizeof(sigreturn_entry) > PAGE_SIZE);
	zero_pages[0] = alloc_page(GFP_KERNEL);
	header_pages[0] = alloc_page(GFP_KERNEL | __GFP_ZERO);
	if (!zero_pages[0] || !header_pages[0])
		panic("cannot allocate guest runtime pages");
	zero = page_address(zero_pages[0]);
	memset(zero, 0x90, PAGE_SIZE);
	memcpy(zero + GFLUX_REWRITE_SYSCALL_SLOTS, syscall_entry, sizeof(syscall_entry));
	memcpy(zero + GFLUX_REWRITE_SIGRETURN_NOSTACK, sigreturn_entry, sizeof(sigreturn_entry));
	if (IS_ENABLED(CONFIG_GFLUX_MPK) && !gflux_exec_bytes_safe(zero, PAGE_SIZE))
		panic("gflux rejects unsafe syscall trampoline bytes");
	header = page_address(header_pages[0]);
	header->syscall_fast = gflux_syscall_fast;
	header->syscall = gflux_syscall;
	header->syscall_rewrite = gflux_syscall_dispatch;
	header->syscall_sigreturn_nostack = gflux_syscall_sigreturn_nostack;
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
		vma = _install_special_mapping(mm, GFLUX_RODATA_ADDR, PAGE_SIZE,
			flags, &header_mapping);
		error = PTR_ERR_OR_ZERO(vma);
	}
	mmap_write_unlock(mm);
	/* exec owns rollback of a failed new mm. No legacy per-CPU UIRET/flags
	 * pages are needed: guest returns use the task-owned context-resume ABI.
	 */
	return error;
}
