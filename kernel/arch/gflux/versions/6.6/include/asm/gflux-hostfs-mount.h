/* SPDX-License-Identifier: GPL-2.0 */
static struct dentry *flux_hostfs_mount(struct file_system_type *type,
					int flags, const char *dev_name,
					void *data)
{
	pr_info("flux_hostfs: mount host root '%s' (%s)\n",
		dev_name ? dev_name : "(null)",
		(flags & SB_RDONLY) ? "ro" : "rw");
	return mount_nodev(type, flags, (void *)dev_name,
			   flux_hostfs_fill_super);
}

#define GFLUX_HOSTFS_MOUNT .mount = flux_hostfs_mount,
