// SPDX-License-Identifier: GPL-2.0
/*
 * gflux_hostfs inode identity and attributes: keying by host mount and inode
 * number, the cached attribute lifetime, statx refresh, and the inode
 * operations of files and symbolic links.
 */
#include <asm/host_call.h>
#include <linux/cred.h>
#include <linux/dcache.h>
#include <linux/fcntl.h>
#include <linux/fs.h>
#include <linux/limits.h>
#include <linux/pagemap.h>
#include <linux/posix_acl.h>
#include <linux/slab.h>
#include <linux/sprintf.h>
#include <linux/stat.h>
#include <linux/string.h>
#include "hostfs.h"

static const struct inode_operations gflux_hostfs_file_iops;
static const struct inode_operations gflux_hostfs_symlink_iops;

/* Caller holds inode->i_lock; pairs with smp_rmb() in gflux_hostfs_attr_valid(). */
static void gflux_hostfs_attr_renew(struct inode *inode)
{
	struct gflux_hostfs_inode *hi = gflux_hostfs_i(inode);
	struct gflux_hostfs_super *sbi = gflux_hostfs_sb(inode->i_sb);

	if (sbi->cache == GFLUX_HOSTFS_CACHE_MUTABLE)
		WRITE_ONCE(hi->attr_expire, jiffies + GFLUX_HOSTFS_TTL);
	else
		WRITE_ONCE(hi->attr_expire, GFLUX_HOSTFS_ATTR_FOREVER);
	smp_wmb();
	WRITE_ONCE(hi->attr_stale, false);
}

/*
 * Mark cached attributes stale and advance attr_seq so an in-flight host
 * statx cannot overwrite this local mutation.
 */
void gflux_hostfs_attr_invalidate(struct inode *inode)
{
	struct gflux_hostfs_inode *hi = gflux_hostfs_i(inode);

	spin_lock(&inode->i_lock);
	WRITE_ONCE(hi->attr_seq, hi->attr_seq + 1);
	WRITE_ONCE(hi->attr_stale, true);
	spin_unlock(&inode->i_lock);
}

bool gflux_hostfs_attr_valid(struct inode *inode)
{
	struct gflux_hostfs_inode *hi = gflux_hostfs_i(inode);
	struct gflux_hostfs_super *sbi = gflux_hostfs_sb(inode->i_sb);

	/*
	 * The host promised to leave an immutable export unchanged, so cached
	 * attributes never expire.
	 */
	if (sbi->cache == GFLUX_HOSTFS_CACHE_IMMUTABLE)
		return true;
	if (READ_ONCE(hi->attr_stale))
		return false;
	smp_rmb();
	return READ_ONCE(hi->attr_expire) == GFLUX_HOSTFS_ATTR_FOREVER ||
	       time_before(jiffies, READ_ONCE(hi->attr_expire));
}

/*
 * Apply host statx attributes to @inode and drop clean cached pages if size or
 * mtime changed.  When @check_seq is true, abort if @inode was mutated or
 * refreshed since @seq was sampled before the host statx call.
 */
static void gflux_hostfs_apply_attr(struct inode *inode,
				    const struct statx *stx,
				    bool check_seq, u64 seq)
{
	struct gflux_hostfs_inode *hi = gflux_hostfs_i(inode);
	struct timespec64 mtime = inode_get_mtime(inode);
	bool invalidate;

	if (check_seq && READ_ONCE(hi->attr_seq) != seq)
		return;
	invalidate = S_ISREG(READ_ONCE(inode->i_mode)) &&
		inode->i_mapping->nrpages &&
		(mtime.tv_sec != stx->stx_mtime.tv_sec ||
		 mtime.tv_nsec != stx->stx_mtime.tv_nsec ||
		 i_size_read(inode) != stx->stx_size);

	/* A mutable export's ACLs may have changed with its attributes. */
	if (gflux_hostfs_sb(inode->i_sb)->cache == GFLUX_HOSTFS_CACHE_MUTABLE)
		forget_all_cached_acls(inode);
	/* Page invalidation may sleep, so do it before taking i_lock. */
	if (invalidate)
		invalidate_mapping_pages(inode->i_mapping, 0, -1);
	spin_lock(&inode->i_lock);
	if (check_seq && hi->attr_seq != seq) {
		spin_unlock(&inode->i_lock);
		return;
	}
	inode->i_mode = stx->stx_mode;
	inode->i_uid = make_kuid(&init_user_ns, stx->stx_uid);
	inode->i_gid = make_kgid(&init_user_ns, stx->stx_gid);
	set_nlink(inode, stx->stx_nlink);
	i_size_write(inode, stx->stx_size);
	inode->i_blocks = stx->stx_blocks;
	inode_set_atime(inode, stx->stx_atime.tv_sec, stx->stx_atime.tv_nsec);
	inode_set_mtime(inode, stx->stx_mtime.tv_sec, stx->stx_mtime.tv_nsec);
	inode_set_ctime(inode, stx->stx_ctime.tv_sec, stx->stx_ctime.tv_nsec);
	WRITE_ONCE(hi->attr_seq, hi->attr_seq + 1);
	gflux_hostfs_attr_renew(inode);
	spin_unlock(&inode->i_lock);
}

void gflux_hostfs_set_attr(struct inode *inode, const struct statx *stx)
{
	gflux_hostfs_apply_attr(inode, stx, false, 0);
}

void gflux_hostfs_set_attr_seq(struct inode *inode, const struct statx *stx,
			       u64 seq)
{
	gflux_hostfs_apply_attr(inode, stx, true, seq);
}

int gflux_hostfs_inode_test(struct inode *inode, void *data)
{
	const struct statx *stx = data;

	return gflux_hostfs_i(inode)->mnt_id == stx->stx_mnt_id &&
	       inode->i_ino == stx->stx_ino &&
	       inode_wrong_type(inode, stx->stx_mode) == false;
}

static int gflux_hostfs_inode_set(struct inode *inode, void *data)
{
	const struct statx *stx = data;

	gflux_hostfs_i(inode)->mnt_id = stx->stx_mnt_id;
	inode->i_ino = stx->stx_ino;
	if (stx->stx_blksize)
		inode->i_blkbits = ilog2(stx->stx_blksize);
	return 0;
}

/* Inodes are keyed by host mount and inode number, and by file type. */
struct inode *gflux_hostfs_iget(struct super_block *sb,
				const struct statx *stx)
{
	struct inode *inode;

	inode = iget5_locked(sb, stx->stx_ino, gflux_hostfs_inode_test,
			     gflux_hostfs_inode_set, (void *)stx);
	if (!inode)
		return ERR_PTR(-ENOMEM);
	if (!(inode_state_read_once(inode) & I_NEW)) {
		gflux_hostfs_set_attr(inode, stx);
		return inode;
	}
	inode->i_mode = stx->stx_mode;
	gflux_hostfs_set_attr(inode, stx);
	if (S_ISDIR(inode->i_mode)) {
		inode->i_op = &gflux_hostfs_dir_iops;
		inode->i_fop = &gflux_hostfs_dir_fops;
	} else if (S_ISLNK(inode->i_mode)) {
		inode->i_op = &gflux_hostfs_symlink_iops;
	} else if (S_ISREG(inode->i_mode)) {
		inode->i_op = &gflux_hostfs_file_iops;
		inode->i_fop = &gflux_hostfs_file_fops;
		inode->i_mapping->a_ops = &gflux_hostfs_aops;
	} else {
		init_special_inode(inode, inode->i_mode,
				   MKDEV(stx->stx_rdev_major, stx->stx_rdev_minor));
		inode->i_op = &gflux_hostfs_file_iops;
	}
	unlock_new_inode(inode);
	return inode;
}

int gflux_hostfs_statx(int dirfd, const char *name, int flags,
		       struct statx *stx)
{
	return host_statx(dirfd, name,
			  flags | AT_SYMLINK_NOFOLLOW | AT_STATX_SYNC_AS_STAT,
			  GFLUX_HOSTFS_STATX, stx);
}

/* Reload attributes of @dentry from the host, using a cached fd if unlinked. */
static int gflux_hostfs_refresh(struct dentry *dentry)
{
	struct inode *inode = d_inode(dentry);
	struct gflux_hostfs_inode *hi = gflux_hostfs_i(inode);
	struct gflux_hostfs_at at;
	struct statx stx;
	u64 seq = gflux_hostfs_attr_seq(inode);
	long fd;
	int err;

	if (!IS_ROOT(dentry) && d_unhashed(dentry)) {
		fd = gflux_hostfs_inode_fd(hi);
		if (fd < 0)
			return 0;
		err = gflux_hostfs_statx(fd, "", AT_EMPTY_PATH, &stx);
	} else {
		err = gflux_hostfs_at_get(dentry, &at);
		if (err)
			return err;
		err = gflux_hostfs_statx(at.dirfd, at.name, at.empty, &stx);
		gflux_hostfs_at_put(&at);
		if (err == -ENOENT && !IS_ROOT(dentry) && d_unhashed(dentry)) {
			fd = gflux_hostfs_inode_fd(hi);
			if (fd < 0)
				return 0;
			err = gflux_hostfs_statx(fd, "", AT_EMPTY_PATH, &stx);
		}
	}
	if (err)
		return err;
	if (gflux_hostfs_inode_test(inode, &stx))
		gflux_hostfs_set_attr_seq(inode, &stx, seq);
	return 0;
}

int gflux_hostfs_getattr(struct mnt_idmap *idmap, const struct path *path,
			 struct kstat *stat, u32 request_mask,
			 unsigned int flags)
{
	struct inode *inode = d_inode(path->dentry);
	struct gflux_hostfs_super *sbi = gflux_hostfs_sb(inode->i_sb);
	unsigned int sync = flags & AT_STATX_SYNC_TYPE;
	int err = 0;

	/*
	 * Only a mutable export has to ask the host again.  An exclusive
	 * export refreshes attributes once after the guest changed them; an
	 * immutable export never does.  A sync flag does not override either,
	 * because this guest owns the authoritative inode state.
	 */
	if (sbi->cache == GFLUX_HOSTFS_CACHE_MUTABLE &&
	    (sync == AT_STATX_FORCE_SYNC ||
	     (sync != AT_STATX_DONT_SYNC && !gflux_hostfs_attr_valid(inode))))
		err = gflux_hostfs_refresh(path->dentry);
	else if (sbi->cache == GFLUX_HOSTFS_CACHE_EXCLUSIVE &&
		 sync != AT_STATX_DONT_SYNC && !gflux_hostfs_attr_valid(inode))
		err = gflux_hostfs_refresh(path->dentry);
	if (err)
		return err;
	generic_fillattr(idmap, request_mask, inode, stat);
	return 0;
}

int gflux_hostfs_setattr(struct mnt_idmap *idmap, struct dentry *dentry,
			 struct iattr *attr)
{
	struct inode *inode = d_inode(dentry);
	unsigned int valid = attr->ia_valid;
	struct gflux_hostfs_at at;
	char root_proc[32];
	long op_dirfd, err;
	const char *op_name;
	int op_flags;
	bool mutated = false;

	err = setattr_prepare(idmap, dentry, attr);
	if (err)
		return err;
	err = gflux_hostfs_at_get(dentry, &at);
	if (err)
		return err;

	/*
	 * Linux 6.8 rejects AT_EMPTY_PATH on fchmodat2() and utimensat(), and
	 * the export root fd is an O_PATH descriptor (fchmod() is also not in
	 * the host seccomp policy). Address the root via "." or /proc/self/fd.
	 */
	if (IS_ROOT(dentry)) {
		op_flags = 0;
		if (S_ISDIR(inode->i_mode)) {
			op_dirfd = at.dirfd;
			op_name = ".";
		} else {
			snprintf(root_proc, sizeof(root_proc), "/proc/self/fd/%d",
				 gflux_hostfs_sb(dentry->d_sb)->fd);
			op_dirfd = AT_FDCWD;
			op_name = root_proc;
		}
	} else {
		op_dirfd = at.dirfd;
		op_name = at.name;
		op_flags = AT_SYMLINK_NOFOLLOW;
	}

	if (valid & ATTR_MODE) {
		/*
		 * The guest resolved the link; the host must not follow one
		 * raced into this name after lookup. Symlink chmod itself is
		 * rejected by notify_change() before this point.
		 */
		err = host_fchmodat2(op_dirfd, op_name, attr->ia_mode, op_flags);
		if (err)
			goto out;
		mutated = true;
		/* chmod also rewrites the mask of a host ACL. */
		forget_all_cached_acls(inode);
	}
	if (valid & (ATTR_UID | ATTR_GID)) {
		struct user_namespace *ns = i_user_ns(inode);
		uid_t uid = (uid_t)-1;
		gid_t gid = (gid_t)-1;

		if (valid & ATTR_UID)
			uid = from_kuid(&init_user_ns,
					from_vfsuid(idmap, ns, attr->ia_vfsuid));
		if (valid & ATTR_GID)
			gid = from_kgid(&init_user_ns,
					from_vfsgid(idmap, ns, attr->ia_vfsgid));

		err = host_fchownat(at.dirfd, at.name, uid, gid,
				    AT_SYMLINK_NOFOLLOW | at.empty);
		if (err)
			goto out;
		mutated = true;
	}
	if (valid & ATTR_SIZE) {
		long fd = -1;

		filemap_invalidate_lock(inode->i_mapping);
		err = filemap_write_and_wait(inode->i_mapping);
		if (!err) {
			if ((valid & ATTR_FILE) && attr->ia_file)
				err = host_ftruncate(gflux_hostfs_file_fd(attr->ia_file),
						     attr->ia_size);
			else if ((fd = gflux_hostfs_open_host(dentry, O_WRONLY)) < 0)
				err = fd;
			else
				err = host_ftruncate(fd, attr->ia_size);
			if (fd >= 0)
				host_close(fd);
		}
		if (!err) {
			mutated = true;
			gflux_hostfs_attr_invalidate(inode);
			truncate_setsize(inode, attr->ia_size);
		}
		filemap_invalidate_unlock(inode->i_mapping);
		if (err)
			goto out;
	}
	if (valid & (ATTR_ATIME | ATTR_MTIME | ATTR_ATIME_SET | ATTR_MTIME_SET)) {
		struct timespec64 ts[2] = {
			{ .tv_nsec = UTIME_OMIT },
			{ .tv_nsec = UTIME_OMIT },
		};

		if (valid & (ATTR_ATIME | ATTR_ATIME_SET))
			ts[0] = attr->ia_atime;
		if (valid & (ATTR_MTIME | ATTR_MTIME_SET))
			ts[1] = attr->ia_mtime;
		err = host_utimensat(op_dirfd, op_name, ts, op_flags);
		if (err)
			goto out;
		mutated = true;
	}
	setattr_copy(idmap, inode, attr);
out:
	/* The host stamped its own ctime (or partially mutated on error). */
	if (!err || mutated)
		gflux_hostfs_attr_invalidate(inode);
	gflux_hostfs_at_put(&at);
	return err;
}

/* A symbolic link's target never changes, so the first read is kept. */
static const char *gflux_hostfs_get_link(struct dentry *dentry,
					 struct inode *inode,
					 struct delayed_call *done)
{
	struct gflux_hostfs_inode *hi = gflux_hostfs_i(inode);
	const char *link = READ_ONCE(hi->link);
	struct gflux_hostfs_at at;
	char *buf;
	long ret;

	if (link)
		return link;
	if (!dentry)
		return ERR_PTR(-ECHILD);
	buf = kmalloc(PATH_MAX, GFP_KERNEL);
	if (!buf)
		return ERR_PTR(-ENOMEM);
	ret = gflux_hostfs_at_get(dentry, &at);
	if (!ret) {
		ret = host_readlinkat(at.dirfd, at.name, buf, PATH_MAX - 1);
		gflux_hostfs_at_put(&at);
	}
	if (ret < 0) {
		kfree(buf);
		return ERR_PTR(ret);
	}
	buf[ret] = '\0';
	link = cmpxchg(&hi->link, NULL, buf);
	if (link) {
		kfree(buf);
		return link;
	}
	return buf;
}

static const struct inode_operations gflux_hostfs_file_iops = {
	.getattr = gflux_hostfs_getattr,
	.setattr = gflux_hostfs_setattr,
	.listxattr = gflux_hostfs_listxattr,
	.get_inode_acl = gflux_hostfs_get_inode_acl,
	.set_acl = gflux_hostfs_set_acl,
};

static const struct inode_operations gflux_hostfs_symlink_iops = {
	.get_link = gflux_hostfs_get_link,
	.getattr = gflux_hostfs_getattr,
	.setattr = gflux_hostfs_setattr,
};
