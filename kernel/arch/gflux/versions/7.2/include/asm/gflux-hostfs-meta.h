/* SPDX-License-Identifier: GPL-2.0 */
static inline void gflux_hostfs_set_times(struct inode *inode, const struct statx *stx)
{
	inode_set_atime(inode, stx->stx_atime.tv_sec, stx->stx_atime.tv_nsec);
	inode_set_mtime(inode, stx->stx_mtime.tv_sec, stx->stx_mtime.tv_nsec);
}

static inline bool gflux_inode_is_new(struct inode *inode)
{
	return inode_state_read_once(inode) & I_NEW;
}

static inline int gflux_hostfs_drop_inode(struct inode *inode)
{
	return 1;
}

static const struct dentry_operations gflux_hostfs_negative_ops = {
	.d_delete = always_delete_dentry,
};

static inline struct dentry *gflux_hostfs_negative_dentry(struct dentry *dentry)
{
	return d_splice_alias_ops(NULL, dentry, &gflux_hostfs_negative_ops);
}
