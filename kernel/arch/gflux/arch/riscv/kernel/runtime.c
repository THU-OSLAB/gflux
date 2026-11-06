// SPDX-License-Identifier: GPL-2.0
#include <linux/mm.h>
#include <asm/host_ops.h>

static vm_fault_t runtime_fault(const struct vm_special_mapping *sm,
				struct vm_area_struct *vma,
				struct vm_fault *vmf)
{
	/* The host preinstalls both pages; the Flux VMA only reserves their ABI. */
	return VM_FAULT_SIGBUS;
}

static const struct vm_special_mapping runtime_mapping = {
	.name = "[flux-runtime]",
	.fault = runtime_fault,
};

/* Expose the read-only gate table and its executable sigreturn trampoline. */
int flux_map_runtime(struct mm_struct *mm)
{
	struct vm_area_struct *vma;
	unsigned long flags = VM_SHARED | VM_MAYSHARE | VM_IO | VM_PFNMAP |
			      VM_DONTDUMP | VM_READ | VM_MAYREAD;
	int ret;

	if (mmap_write_lock_killable(mm))
		return -EINTR;
	vma = _install_special_mapping(mm, FLUX_RODATA_ADDR, PAGE_SIZE, flags,
				       &runtime_mapping);
	ret = PTR_ERR_OR_ZERO(vma);
	if (!ret) {
		vma = _install_special_mapping(mm, FLUX_RODATA_ADDR + PAGE_SIZE,
					       PAGE_SIZE,
					       flags | VM_EXEC | VM_MAYEXEC,
					       &runtime_mapping);
		ret = PTR_ERR_OR_ZERO(vma);
	}
	mmap_write_unlock(mm);
	return ret;
}
