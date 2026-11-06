/* SPDX-License-Identifier: GPL-2.0 */
static inline void gflux_hostfs_set_times(struct inode *inode, const struct statx *stx)
{
	inode->i_atime = (struct timespec64){ stx->stx_atime.tv_sec,
					      stx->stx_atime.tv_nsec };
	inode->i_mtime = (struct timespec64){ stx->stx_mtime.tv_sec,
					      stx->stx_mtime.tv_nsec };
}

static inline bool gflux_inode_is_new(struct inode *inode)
{
	return inode->i_state & I_NEW;
}

static inline int gflux_hostfs_drop_inode(struct inode *inode)
{
	return 1;
}

static inline struct dentry *gflux_hostfs_negative_dentry(struct dentry *dentry)
{
	d_set_d_op(dentry, &simple_dentry_operations);
	d_add(dentry, NULL);
	return NULL;
}
