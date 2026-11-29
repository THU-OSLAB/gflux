#define pr_fmt(fmt) "gflux: " fmt

#include <linux/mman.h>
#include <linux/module.h>
#include <linux/cdev.h>
#include <linux/fs.h>
#include <linux/kernel.h>
#include <linux/file.h>
#include <linux/io.h>
#include <linux/mm.h>
#include <linux/mm_types.h>
#include <linux/hugetlb.h>
#include <linux/ptrace.h>
#include <asm/syscall.h>
#include <asm/pgtable.h>
#ifdef CONFIG_X86
#include <asm/apic.h>
#endif

#include "chardev.h"
#include "hook.h"
#include "mm.h"
#include "switcher.h"
#include "symbols.h"

/* shared memory region between kernel and user space */
__read_mostly struct gflux_shm *gflux_shm;

struct gflux_dev {
	const char *name;
	int init;
	int minor;
	struct cdev cdev;
	struct file_operations fops;
};

static dev_t gflux_dev_base;
static int gflux_dev_region_init;

static long gflux_ioctl(struct file *filp, unsigned int cmd, unsigned long arg)
{
	switch (cmd) {
	case GFLUX_DEV_IO_POSSIBLE_CPUS:
		return arg ? -EINVAL : (long)nr_cpu_ids;
	case GFLUX_DEV_IO_START_MAP_SHARED:
		return gflux_mm_hook_install();
	case GFLUX_DEV_IO_END_MAP_SHARED:
		return gflux_mm_hook_remove();
	case GFLUX_DEV_IO_EXECVE:
		return gflux_execve(arg);
	case GFLUX_DEV_IO_DUMP_VMAS:
		/* Retired diagnostic ioctl; use host /proc/<pid>/maps. */
		return 0;
	default:
		pr_err("unknown ioctl command: %u\n", cmd);
		return -EINVAL; // Not a typewriter (invalid command)
	}
	return 0;
}

static int gflux_mmap(struct file *filp, struct vm_area_struct *vma)
{
	int err;
	unsigned long pfn;
	size_t shm_size = sizeof(struct gflux_shm);

	if (vma->vm_end - vma->vm_start < shm_size)
		return -EINVAL;

	pfn = virt_to_phys((void __force *)gflux_shm) >> PAGE_SHIFT;

	err = remap_pfn_range(vma, vma->vm_start, pfn, shm_size,
			      vma->vm_page_prot);

	pr_info("mmap: vma [%lx-%lx], size %lu, pfn %lx, err %d\n",
		vma->vm_start, vma->vm_end, shm_size, pfn, err);

	return err;
}

/* The control mapping always projects the module's fixed shared allocation. */
bool gflux_control_vma_shared(const struct vm_area_struct *vma)
{
	return vma->vm_file && vma->vm_file->f_op->mmap == gflux_mmap;
}

static long gflux_mm_ioctl(struct file *filp, unsigned int cmd,
			  unsigned long arg)
{
	struct gflux_mm_ctx *ctx = (struct gflux_mm_ctx *)filp->private_data;
	long err = 0;

	if (!ctx || !kref_get_unless_zero(&ctx->refcount))
		return -EINVAL;

	switch (cmd) {
	case GFLUX_DEV_IO_UPF_SETUP:
	case GFLUX_DEV_IO_UPF_ROOT:
	case GFLUX_DEV_IO_UPF_ATTACH:
	case GFLUX_DEV_IO_UPF_FAULT:
	case GFLUX_DEV_IO_UPF_SWITCH:
	case GFLUX_DEV_IO_UPF_TABLE:
		err = -EOPNOTSUPP;
		break;
	case GFLUX_DEV_IO_MM_FEATURES:
		err = IS_ENABLED(CONFIG_HUGETLB_PMD_PAGE_TABLE_SHARING) ?
			GFLUX_MM_FEATURE_HUGETLB_PMD_SHARE : 0;
		break;
	case GFLUX_DEV_IO_PREPARE_FORK_FAULTS:
		/* The old bounded snapshot was optional; old guests fall back. */
		err = -EOPNOTSUPP;
		break;
	case GFLUX_DEV_IO_BIND_FORK_PROJECTION:
		err = gflux_bind_fork_projection(ctx, arg);
		break;
	case GFLUX_DEV_IO_FLUSH_USER_MM:
		err = gflux_flush_user_mm(ctx, arg);
		break;
	case GFLUX_DEV_IO_ELASTIC_CREATE:
		err = gflux_elastic_create(arg);
		break;
	case GFLUX_DEV_IO_COPY_PAIRED_MM:
	case GFLUX_DEV_IO_COPY_MM:
		err = gflux_copy_mm(ctx, (int __user *)arg, true, cmd == GFLUX_DEV_IO_COPY_PAIRED_MM);
		break;
	case GFLUX_DEV_IO_COPY_PAIRED_EXEC_MM:
	case GFLUX_DEV_IO_COPY_EXEC_MM:
		err = gflux_copy_mm(ctx, (int __user *)arg, false, cmd == GFLUX_DEV_IO_COPY_PAIRED_EXEC_MM);
		break;
	case GFLUX_DEV_IO_RELEASE_MM:
		err = gflux_release_mm(ctx, arg);
		break;
	case GFLUX_DEV_IO_SWITCH_MM:
		err = gflux_switch_mm(ctx, arg >> 32, arg);
		break;
	case GFLUX_DEV_IO_RESERVE_ALIAS_RANGE:
		err = gflux_prepare_alias_reservation(ctx, arg);
		break;
	case GFLUX_DEV_IO_ALIAS_PAGES:
		err = gflux_alias_pages(ctx, arg);
		break;
	case GFLUX_DEV_IO_UNALIAS_USER_MM:
		err = gflux_unalias_user_mm(ctx, arg);
		break;
	case GFLUX_DEV_IO_UNALIAS_PAGES:
		err = gflux_unalias_pages(ctx, arg);
		break;
	case GFLUX_DEV_IO_UNALIAS_KERNEL_PAGES:
		err = gflux_unalias_kernel_pages(ctx, arg);
		break;
	case GFLUX_DEV_IO_FORK_ALIAS_BEGIN:
		err = gflux_fork_alias_begin(ctx, arg);
		break;
	case GFLUX_DEV_IO_FORK_ALIAS_END:
		err = gflux_fork_alias_end(ctx, arg);
		break;
	case GFLUX_DEV_IO_GET_BASE_MAPS:
		err = gflux_mm_get_base_maps(ctx, arg);
		break;
	case GFLUX_DEV_IO_GET_APP_MAPS:
		err = gflux_mm_get_app_maps(ctx, arg);
		break;
	case GFLUX_DEV_IO_GET_APP_SMAPS:
		err = gflux_mm_get_app_smaps(ctx, arg);
		break;
	case GFLUX_DEV_IO_THREAD_STATE:
		err = gflux_thread_register(ctx, arg);
		break;
	case GFLUX_DEV_IO_RUN:
		err = gflux_thread_run(ctx);
		break;
	case GFLUX_DEV_IO_HALT:
		err = gflux_thread_halt(ctx);
		break;
	case GFLUX_DEV_IO_POST:
		err = gflux_thread_post(ctx, arg);
		break;
	case GFLUX_DEV_IO_TIMER:
		err = gflux_thread_timer_set(ctx, arg);
		break;
	default:
		pr_err("unknown mm ioctl command: %u\n", cmd);
		err = -EINVAL;
		break;
	}

	kref_put(&ctx->refcount, gflux_mm_ctx_release);
	return err;
}

static int gflux_mm_open(struct inode *inode, struct file *filp)
{
	int err;

	pr_info("mm device opened %lx\n", (unsigned long)filp);
	err = gflux_mm_setup_ctx(filp);
	if (err)
		pr_err("failed to setup mm context: %d\n", err);

	return err;
}

static int gflux_mm_release(struct inode *inode, struct file *filp)
{
	struct gflux_mm_ctx *ctx = (struct gflux_mm_ctx *)filp->private_data;
	if (ctx) {
		filp->private_data = NULL;
		kref_put(&ctx->refcount, gflux_mm_ctx_release);
	}
	pr_info("mm device released %lx\n", (unsigned long)filp);
	return 0;
}

static struct gflux_dev gflux_devs[] = {
	[GFLUX_DEV] = {
		.minor = GFLUX_DEV,
		.name = GFLUX_DEV_NAME,
		.fops = {
			.owner = THIS_MODULE,
			.unlocked_ioctl = gflux_ioctl,
			.mmap = gflux_mmap,
		}
	},
	[GFLUX_MM_DEV] = {
		.minor = GFLUX_MM_DEV,
		.name = GFLUX_MM_DEV_NAME,
		.fops = {
			.owner = THIS_MODULE,
			.unlocked_ioctl = gflux_mm_ioctl,
			.open = gflux_mm_open,
			.release = gflux_mm_release,
		},
	},
};

static int gflux_dev_init(struct gflux_dev *dev)
{
	int err;
	dev_t devno = MKDEV(MAJOR(gflux_dev_base), dev->minor);

	cdev_init(&dev->cdev, &dev->fops);
	err = cdev_add(&dev->cdev, devno, 1);
	if (err) {
		pr_err("failed to add cdev for %s (%d:%d): %d\n", dev->name,
		       MAJOR(devno), MINOR(devno), err);
		return err;
	}

	dev->init = 1;

	pr_info("device %s %d:%d initialized at /dev/%s\n", dev->name,
		MAJOR(devno), MINOR(devno), dev->name);

	return 0;
}

static void gflux_dev_del(struct gflux_dev *dev)
{
	if (!dev->init)
		return;

	cdev_del(&dev->cdev);
	dev->init = 0;

	pr_info("device %s unregistered\n", dev->name);
}

static int __init gflux_init(void)
{
	int err, i;
	size_t size;
	unsigned int order;

	pr_info("---- gflux Kernel Module Initializing ----\n");

	err = gflux_symbols_init();
	if (err) {
		pr_err("failed to resolve host symbols: %d\n", err);
		return err;
	}
	err = gflux_switcher_init();
	if (err)
		return err;

	err = alloc_chrdev_region(&gflux_dev_base, 0, GFLUX_NR_DEVS,
				  GFLUX_DEV_NAME);
	if (err) {
		pr_err("failed to allocate char dev region: %d\n", err);
		return err;
	}
	gflux_dev_region_init = 1;

	for (i = 0; i < GFLUX_NR_DEVS; i++) {
		err = gflux_dev_init(&gflux_devs[i]);
		if (err) {
			pr_err("failed to init device %s\n", gflux_devs[i].name);
			goto fail_dev_init;
		}
	}

	size = sizeof(struct gflux_shm);
	if (size > 2 * 1024 * 1024) {
		pr_err("shared memory size %zu exceeds 2MB\n", size);
		err = -ENOMEM;
		goto fail_shm;
	}
	order = get_order(size);

	// We need to alloc contiguous pages for the shared memory region.
	gflux_shm = (struct gflux_shm *)__get_free_pages(GFP_KERNEL | __GFP_ZERO,
						       order);
	if (!gflux_shm) {
		pr_err("failed to allocate shared memory\n");
		err = -ENOMEM;
		goto fail_shm;
	}

	gflux_shm->nr_cpus = nr_cpu_ids;
	pr_info("number of CPUs: %d\n", nr_cpu_ids);
	pr_info("shared memory allocated at %llx\n", (u64)gflux_shm);

	err = gflux_mm_hook_init();
	if (err) {
		pr_err("failed to initialize mm hooks: %d\n", err);
		goto fail_filter;
	}

	return 0;
fail_filter:
	free_pages((unsigned long)gflux_shm, order);
fail_shm:
fail_dev_init:
	for (i = 0; i < GFLUX_NR_DEVS; i++)
		gflux_dev_del(&gflux_devs[i]);
	if (gflux_dev_region_init) {
		unregister_chrdev_region(gflux_dev_base, GFLUX_NR_DEVS);
		gflux_dev_region_init = 0;
	}
	return err;
}

static void __exit gflux_exit(void)
{
	int i;
	unsigned int order = get_order(sizeof(struct gflux_shm));

	gflux_mm_hook_exit();

	free_pages((unsigned long)gflux_shm, order);

	for (i = 0; i < GFLUX_NR_DEVS; i++)
		gflux_dev_del(&gflux_devs[i]);

	if (gflux_dev_region_init) {
		unregister_chrdev_region(gflux_dev_base, GFLUX_NR_DEVS);
		gflux_dev_region_init = 0;
	}

	pr_info("---- gflux Kernel Module Exited ----\n");
}

module_init(gflux_init);
module_exit(gflux_exit);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("Kaifu Tian");
MODULE_DESCRIPTION("gflux host module");
MODULE_VERSION("0.01");
