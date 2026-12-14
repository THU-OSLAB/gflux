// SPDX-License-Identifier: GPL-2.0
/* Control operations and module lifetime for the host process. */
#include <linux/fs.h>
#include <linux/miscdevice.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <gflux/linux/abi.h>

#include "switcher.h"
#include "symbols.h"

static long gflux_mm_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	struct gflux_mm_ctx *ctx = file->private_data;

	if (current->mm != ctx->mm)
		return -EINVAL;

	switch (cmd) {
	case GFLUX_DEV_IO_REGISTER_RAM:
		return gflux_register_ram(ctx, arg);
	case GFLUX_DEV_IO_PTE_BATCH:
		return gflux_pte_batch(ctx, arg);
	case GFLUX_DEV_IO_ASPACE_CREATE:
		return arg ? -EINVAL : gflux_aspace_create(ctx);
	case GFLUX_DEV_IO_ASPACE_DESTROY:
		return gflux_aspace_destroy(ctx, arg);
	case GFLUX_DEV_IO_MAP_VMALLOC:
		return gflux_map_vmalloc(ctx, arg);
	default:
		return gflux_vcpu_ioctl(ctx, cmd, arg);
	}
}

/* Expose only logical identities. The switcher uses its own kernel
 * records to decide whether a translation is still usable.
 */
static int gflux_mmap_hints(struct file *file, struct vm_area_struct *vma)
{
	struct gflux_mm_ctx *ctx = file->private_data;
	struct gflux_vcpu *vcpu;

	if (current->mm != ctx->mm || vma->vm_pgoff ||
	    vma->vm_end - vma->vm_start != PAGE_SIZE ||
	    !(vma->vm_flags & VM_SHARED) || (vma->vm_flags & (VM_WRITE | VM_EXEC)))
		return -EINVAL;
	vcpu = gflux_current_vcpu(ctx);
	if (!vcpu)
		return -ENOENT;
	vm_flags_clear(vma, VM_MAYWRITE | VM_MAYEXEC);
	vm_flags_set(vma, VM_DONTEXPAND | VM_DONTDUMP | VM_DONTCOPY);
	return vm_insert_page(vma, vma->vm_start, virt_to_page(vcpu->hints));
}

static const struct file_operations gflux_mm_fops = {
	.owner = THIS_MODULE,
	.open = gflux_mm_open,
	.mmap = gflux_mmap_hints,
	.release = gflux_mm_release,
	.unlocked_ioctl = gflux_mm_ioctl,
};

/* Each open file is one guest instance in the opening host mm. */
static struct miscdevice gflux_device = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = GFLUX_DEV_NAME,
	.fops = &gflux_mm_fops,
	.mode = 0600,
};

static int __init gflux_init(void)
{
	int err = gflux_symbols_init();

	if (err)
		return err;
	err = gflux_switcher_init();
	if (err)
		return err;
	err = misc_register(&gflux_device);
	if (err)
		gflux_switcher_exit();
	return err;
}

static void __exit gflux_exit(void)
{
	misc_deregister(&gflux_device);
	gflux_switcher_exit();
}

module_init(gflux_init);
module_exit(gflux_exit);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("Kaifu Tian");
MODULE_DESCRIPTION("gflux host module");
