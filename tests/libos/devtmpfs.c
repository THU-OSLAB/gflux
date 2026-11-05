// SPDX-License-Identifier: GPL-2.0
/* Check device discovery and ownership after boot creation and removal. */
#include <linux/device.h>
#include <linux/completion.h>
#include <linux/fs.h>
#include <linux/init.h>
#include <linux/kdev_t.h>
#include <linux/kthread.h>
#include <linux/mm.h>
#include <linux/mount.h>
#include <linux/namei.h>
#include <linux/slab.h>
#include <linux/sched/mm.h>

static char *probe_node(const struct device *dev, umode_t *mode,
			kuid_t *uid, kgid_t *gid)
{
	if (mode)
		*mode = 0640;
	if (uid)
		*uid = KUIDT_INIT(123);
	if (gid)
		*gid = KGIDT_INIT(456);
	return kstrdup(dev->id == 1 ? "gflux-probe/nested" :
		       dev->id == 2 ? "gflux-probe-runtime" : "gflux-probe-flat",
		       GFP_KERNEL);
}

static void probe_release(struct device *dev)
{
	kfree(dev);
}

static const struct device_type probe_type = {
	.devnode = probe_node,
	.release = probe_release,
};

static struct device *create_probe(struct class *class, dev_t base, int index)
{
	struct device *dev = kzalloc(sizeof(*dev), GFP_KERNEL);
	int ret;

	BUG_ON(!dev);
	device_initialize(dev);
	dev->class = class;
	dev->devt = base + index;
	dev->id = index;
	dev->type = &probe_type;
	ret = dev_set_name(dev, "gflux-probe-%d", index);
	if (!ret)
		ret = device_add(dev);
	if (ret)
		panic("gflux device probe creation failed: %d", ret);
	return dev;
}

static void check_node(struct dentry *parent, const char *name, dev_t devt,
		       umode_t mode, unsigned int uid, unsigned int gid, bool present)
{
	struct dentry *entry = lookup_one_len_unlocked(name, parent, strlen(name));
	struct inode *inode;

	BUG_ON(IS_ERR(entry));
	inode = d_inode(entry);
	BUG_ON(!!inode != present);
	if (present)
		BUG_ON(!S_ISCHR(inode->i_mode) || inode->i_rdev != devt ||
		       (inode->i_mode & 0777) != mode ||
		       __kuid_val(inode->i_uid) != uid || __kgid_val(inode->i_gid) != gid);
	dput(entry);
}

struct runtime_probe {
	struct completion done;
	struct class *class;
	struct device *device;
	dev_t base;
};

static int runtime_create(void *argument)
{
	struct runtime_probe *probe = argument;
	struct mm_struct *mm = mm_alloc();

	BUG_ON(!mm);
	/* A caller with a user mm must retain the original worker path. */
	kthread_use_mm(mm);
	probe->device = create_probe(probe->class, probe->base, 2);
	kthread_unuse_mm(mm);
	mmput(mm);
	complete(&probe->done);
	return 0;
}

static int __init gflux_devtmpfs_test(void)
{
	static const char groups[] = "pqrstuvwxyzabcde";
	struct file_system_type *type = get_fs_type("devtmpfs");
	struct vfsmount *mount;
	struct class *class;
	struct device *flat, *nested;
	struct dentry *directory;
	struct runtime_probe runtime;
	struct task_struct *task;
	dev_t base;
	char name[8];
	int i;

	BUG_ON(!type);
	mount = vfs_kern_mount(type, 0, "devtmpfs", NULL);
	put_filesystem(type);
	BUG_ON(IS_ERR(mount));
	for (i = 0; i < CONFIG_LEGACY_PTY_COUNT; i++) {
		snprintf(name, sizeof(name), "pty%c%x", groups[i / 16], i % 16);
		check_node(mount->mnt_root, name, MKDEV(2, i), 0600, 0, 0, true);
		snprintf(name, sizeof(name), "tty%c%x", groups[i / 16], i % 16);
		check_node(mount->mnt_root, name, MKDEV(3, i), 0600, 0, 0, true);
	}
	BUG_ON(alloc_chrdev_region(&base, 0, 3, "gflux-devtmpfs-probe"));
	class = class_create("gflux-devtmpfs-probe");
	BUG_ON(IS_ERR(class));
	flat = create_probe(class, base, 0);
	nested = create_probe(class, base, 1);
	check_node(mount->mnt_root, "gflux-probe-flat", base, 0640, 123, 456, true);
	directory = lookup_one_len_unlocked("gflux-probe", mount->mnt_root, 11);
	BUG_ON(IS_ERR(directory) || !d_inode(directory));
	check_node(directory, "nested", base + 1, 0640, 123, 456, true);
	dput(directory);
	runtime.class = class;
	runtime.base = base;
	init_completion(&runtime.done);
	task = kthread_run(runtime_create, &runtime, "gflux-dev-runtime");
	BUG_ON(IS_ERR(task));
	wait_for_completion(&runtime.done);
	check_node(mount->mnt_root, "gflux-probe-runtime", base + 2, 0640, 123, 456, true);
	device_unregister(flat);
	device_unregister(nested);
	device_unregister(runtime.device);
	check_node(mount->mnt_root, "gflux-probe-flat", base, 0640, 123, 456, false);
	check_node(mount->mnt_root, "gflux-probe-runtime", base + 2, 0640, 123, 456, false);
	class_destroy(class);
	unregister_chrdev_region(base, 3);
	mntput(mount);
	pr_info("gflux devtmpfs test passed: legacy_nodes=%d ownership=1 nested=1 runtime_mm=1 removal=1\n",
		2 * CONFIG_LEGACY_PTY_COUNT);
	return 0;
}
late_initcall(gflux_devtmpfs_test);
