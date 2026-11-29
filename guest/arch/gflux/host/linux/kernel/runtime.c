// SPDX-License-Identifier: GPL-2.0
#include <linux/mm.h>
#include <asm/host_ops.h>
static vm_fault_t gflux_runtime_fault(const struct vm_special_mapping *sm,
				    struct vm_area_struct *vma,
				    struct vm_fault *vmf)
{
	return VM_FAULT_SIGBUS;
}

static const struct vm_special_mapping gflux_runtime_mapping = {
	.name = "[gflux-runtime]",
	.fault = gflux_runtime_fault,
};

int gflux_map_runtime(struct mm_struct *mm)
{
	struct vm_area_struct *vma;
	unsigned long flags = VM_READ | VM_MAYREAD | VM_SHARED | VM_MAYSHARE |
		VM_IO | VM_PFNMAP | VM_DONTDUMP;
	int ret;

	if (mmap_write_lock_killable(mm))
		return -EINTR;
	vma = _install_special_mapping(mm, GFLUX_RODATA_ADDR,
		GFLUX_RODATA_HEADER_SIZE, flags, &gflux_runtime_mapping);
	ret = PTR_ERR_OR_ZERO(vma);
	if (ret)
		goto out;
	vma = _install_special_mapping(mm, GFLUX_RETURN_ADDR,
		GFLUX_RETURN_AREA_SIZE, flags | VM_WRITE | VM_MAYWRITE,
		&gflux_runtime_mapping);
	ret = PTR_ERR_OR_ZERO(vma);
out:
	mmap_write_unlock(mm);
	return ret;
}
