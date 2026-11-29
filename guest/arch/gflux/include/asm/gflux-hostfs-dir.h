/* SPDX-License-Identifier: GPL-2.0 */
static struct dentry * flux_hostfs_mkdir(struct mnt_idmap *idmap, struct inode *dir,
		struct dentry *dentry, umode_t mode)
{
	int result = flux_hostfs_do_mkdir(idmap, dir, dentry, mode);

	return result ? ERR_PTR(result) : NULL;
}
