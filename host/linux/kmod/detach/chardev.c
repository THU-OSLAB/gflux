// SPDX-License-Identifier: GPL-2.0
/* Control operations and module lifetime for the Linux mm backend. */
#include <linux/fs.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <gflux/linux/abi.h>
#include "vcpu.h"
#include "aspace.h"
#include "symbols.h"
#include "entry/detach.h"

static long gflux_mm_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	struct gflux_mm_ctx *ctx = file->private_data;
	struct gflux_detach_mapping mapping;

	if (cmd == GFLUX_DEV_IO_ASPACE_BIND)
		return arg > INT_MAX ? -EINVAL : gflux_aspace_bind(file, arg);
	if (current->mm != ctx->control_mm) {
		struct gflux_vcpu *vcpu = gflux_current_vcpu(ctx);

		if (!vcpu || !vcpu->aspace || vcpu->aspace->mm != current->mm)
			return -EXDEV;
	}
	switch (cmd) {
	case GFLUX_DEV_IO_POSSIBLE_CPUS:
		return nr_cpu_ids;
	case GFLUX_DETACH_GUEST:
		return current->mm == ctx->control_mm ? gflux_runtime_register(ctx, arg) : -EXDEV;
	case GFLUX_DETACH_RUN:
		return gflux_run(file);
	case GFLUX_DETACH_LEAVE:
		return gflux_leave(file);
	case GFLUX_DEV_IO_MAP_VMALLOC:
	case GFLUX_DETACH_VUNMAP:
		return gflux_runtime_vmalloc(ctx, cmd, arg);
	case GFLUX_DEV_IO_PTE_BATCH:
		return gflux_pte_batch(ctx, arg);
	case GFLUX_DEV_IO_REGISTER_RAM:
		return current->mm == ctx->control_mm ? gflux_register_ram(ctx, arg) : -EXDEV;
	case GFLUX_DEV_IO_ASPACE_CREATE:
		return arg ? -EINVAL : gflux_aspace_create(ctx);
	case GFLUX_DEV_IO_ASPACE_DESTROY:
		return gflux_aspace_destroy(ctx, arg);
	case GFLUX_DETACH_ASPACE_MAP:
	case GFLUX_DETACH_ASPACE_UNMAP:
		if (copy_from_user(&mapping, (void __user *)arg, sizeof(mapping)))
			return -EFAULT;
		return gflux_aspace_map(ctx, cmd, &mapping);
	default:
		return gflux_vcpu_ioctl(ctx, cmd, arg);
	}
}

static const struct file_operations gflux_mm_fops = {
	.owner = THIS_MODULE,
	.open = gflux_mm_open,
	.release = gflux_mm_release,
	.unlocked_ioctl = gflux_mm_ioctl,
};

static struct miscdevice detach_device = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = "gflux_detach",
	.fops = &gflux_mm_fops,
	.mode = 0600,
};

static int __init detach_init(void)
{
	int ret = gflux_symbols_init();

	if (ret)
		return ret;
	ret = gflux_mm_init();
	if (ret)
		return ret;
	ret = gflux_vcpu_init();
	if (ret)
		return ret;
	ret = gflux_detach_init();
	if (!ret)
		ret = misc_register(&detach_device);
	if (ret) {
		gflux_detach_exit();
		gflux_vcpu_exit();
	}
	return ret;
}

static void __exit detach_exit(void)
{
	misc_deregister(&detach_device);
	gflux_vcpu_exit();
	gflux_detach_exit();
}

module_init(detach_init);
module_exit(detach_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("gflux Linux-owned execution address spaces");
