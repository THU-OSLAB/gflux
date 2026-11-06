/* SPDX-License-Identifier: GPL-2.0 */
static int flux_hostfs_mkdir(struct mnt_idmap *idmap, struct inode *dir,
		struct dentry *dentry, umode_t mode)
{
	return flux_hostfs_do_mkdir(idmap, dir, dentry, mode);
}
