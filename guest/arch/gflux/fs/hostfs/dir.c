// SPDX-License-Identifier: GPL-2.0
/*
 * gflux_hostfs directories: the directory-descriptor LRU, the host location
 * of a dentry, lookup and revalidation, creation and removal, and readdir.
 */
#include <asm/host_call.h>
#include <linux/cred.h>
#include <linux/dcache.h>
#include <linux/dirent.h>
#include <linux/fcntl.h>
#include <linux/fs.h>
#include <linux/limits.h>
#include <linux/namei.h>
#include <linux/openat2.h>
#include <linux/slab.h>
#include <linux/stat.h>
#include <linux/string.h>
#include "hostfs.h"

/*
 * Open the host directory of @dentry from the export root without following
 * links or leaving the export, and check that it is still this inode: the
 * host may have renamed it since the guest looked it up.
 */
static long gflux_hostfs_dir_open(struct dentry *dentry)
{
	struct open_how how = {
		.flags = O_PATH | O_DIRECTORY | O_CLOEXEC,
		.resolve = RESOLVE_BENEATH | RESOLVE_NO_SYMLINKS |
			   RESOLVE_NO_MAGICLINKS,
	};
	struct inode *inode = d_inode(dentry);
	struct statx stx;
	char *buf = __getname(), *path;
	long fd;

	if (!buf)
		return -ENOMEM;
	path = dentry_path_raw(dentry, buf, PATH_MAX);
	if (IS_ERR(path)) {
		__putname(buf);
		return PTR_ERR(path);
	}
	fd = host_openat2(gflux_hostfs_sb(dentry->d_sb)->fd,
			  path + 1, &how, sizeof(how));
	__putname(buf);
	if (fd < 0)
		return fd;
	if (gflux_hostfs_statx(fd, "", AT_EMPTY_PATH, &stx) ||
	    !gflux_hostfs_inode_test(inode, &stx)) {
		host_close(fd);
		return -ESTALE;
	}
	return fd;
}

/*
 * Return the host descriptor of directory @dentry with a use reference; the
 * least recently used unreferenced descriptors beyond the limit are closed.
 */
long gflux_hostfs_dir_get(struct dentry *dentry)
{
	struct gflux_hostfs_inode *hi = gflux_hostfs_i(d_inode(dentry));
	struct gflux_hostfs_super *sbi = gflux_hostfs_sb(dentry->d_sb);
	struct gflux_hostfs_inode *victim, *next;
	int closing[8], nr_closing = 0;
	long fd;

	if (IS_ROOT(dentry))
		return sbi->fd;
	spin_lock(&sbi->dir_lock);
	if (hi->dir_fd >= 0) {
		hi->dir_users++;
		list_move_tail(&hi->dir_lru, &sbi->dir_lru);
		fd = hi->dir_fd;
		spin_unlock(&sbi->dir_lock);
		return fd;
	}
	spin_unlock(&sbi->dir_lock);

	fd = gflux_hostfs_dir_open(dentry);
	if (fd < 0)
		return fd;
	spin_lock(&sbi->dir_lock);
	if (hi->dir_fd >= 0) {
		closing[nr_closing++] = fd;
		fd = hi->dir_fd;
		list_move_tail(&hi->dir_lru, &sbi->dir_lru);
	} else {
		hi->dir_fd = fd;
		list_add_tail(&hi->dir_lru, &sbi->dir_lru);
		sbi->nr_dir_fds++;
	}
	hi->dir_users++;
	list_for_each_entry_safe(victim, next, &sbi->dir_lru, dir_lru) {
		if (sbi->nr_dir_fds <= GFLUX_HOSTFS_DIR_FDS ||
		    nr_closing == ARRAY_SIZE(closing))
			break;
		if (victim->dir_users)
			continue;
		closing[nr_closing++] = victim->dir_fd;
		victim->dir_fd = -1;
		list_del_init(&victim->dir_lru);
		sbi->nr_dir_fds--;
	}
	spin_unlock(&sbi->dir_lock);
	while (nr_closing)
		host_close(closing[--nr_closing]);
	return fd;
}

void gflux_hostfs_dir_put(struct dentry *dentry)
{
	struct gflux_hostfs_super *sbi = gflux_hostfs_sb(dentry->d_sb);

	if (IS_ROOT(dentry))
		return;
	spin_lock(&sbi->dir_lock);
	gflux_hostfs_i(d_inode(dentry))->dir_users--;
	spin_unlock(&sbi->dir_lock);
}

/* An evicted directory leaves the descriptor cache and closes its fd. */
void gflux_hostfs_dir_evict(struct inode *inode)
{
	struct gflux_hostfs_super *sbi = gflux_hostfs_sb(inode->i_sb);
	struct gflux_hostfs_inode *hi = gflux_hostfs_i(inode);
	int dir_fd;

	spin_lock(&sbi->dir_lock);
	dir_fd = hi->dir_fd;
	if (dir_fd >= 0) {
		list_del(&hi->dir_lru);
		sbi->nr_dir_fds--;
	}
	spin_unlock(&sbi->dir_lock);
	if (dir_fd >= 0)
		host_close(dir_fd);
}

int gflux_hostfs_at_get(struct dentry *dentry, struct gflux_hostfs_at *at)
{
	if (IS_ROOT(dentry)) {
		at->parent = NULL;
		at->name = "";
		at->dirfd = gflux_hostfs_sb(dentry->d_sb)->fd;
		at->empty = AT_EMPTY_PATH;
		return 0;
	}
	at->parent = dget_parent(dentry);
	at->dirfd = gflux_hostfs_dir_get(at->parent);
	if (at->dirfd < 0) {
		dput(at->parent);
		return at->dirfd;
	}
	take_dentry_name_snapshot(&at->snapshot, dentry);
	at->name = at->snapshot.name.name;
	at->empty = 0;
	return 0;
}

void gflux_hostfs_at_put(struct gflux_hostfs_at *at)
{
	if (!at->parent)
		return;
	release_dentry_name_snapshot(&at->snapshot);
	gflux_hostfs_dir_put(at->parent);
	dput(at->parent);
}

/*
 * Only a mutable export revalidates names.  Exclusive and immutable exports
 * have no d_revalidate op, so the VFS default accepts cached positive and
 * negative dentries until memory pressure drops them: their names cannot
 * change behind the guest.
 */
static void gflux_hostfs_dentry_expire(struct dentry *dentry)
{
	if (gflux_hostfs_sb(dentry->d_sb)->cache == GFLUX_HOSTFS_CACHE_MUTABLE)
		dentry->d_time = jiffies + GFLUX_HOSTFS_TTL;
}

static struct dentry *gflux_hostfs_lookup(struct inode *dir,
					 struct dentry *dentry,
					 unsigned int flags)
{
	struct inode *inode = NULL;
	struct statx stx;
	long dirfd;
	int err;

	if (dentry->d_name.len > NAME_MAX)
		return ERR_PTR(-ENAMETOOLONG);
	/* A dcache miss needs one host statx to instantiate the inode.  Cached
	 * names are not looked up again, and exclusive or immutable exports
	 * install no d_revalidate, so this is the only per-name host call.
	 */
	dirfd = gflux_hostfs_dir_get(dentry->d_parent);
	if (dirfd < 0)
		return ERR_PTR(dirfd);
	err = gflux_hostfs_statx(dirfd, dentry->d_name.name, 0, &stx);
	gflux_hostfs_dir_put(dentry->d_parent);
	if (err && err != -ENOENT)
		return ERR_PTR(err);
	if (!err) {
		inode = gflux_hostfs_iget(dir->i_sb, &stx);
		if (IS_ERR(inode))
			return ERR_CAST(inode);
	}
	gflux_hostfs_dentry_expire(dentry);
	return d_splice_alias(inode, dentry);
}

/*
 * On an export the host may change, a dentry is trusted for one lifetime;
 * after it the name is looked up again and must still name the same object.
 * Returning 0 makes the VFS invalidate the dentry and detach every mount on
 * it, so only a name that now names another object or nothing may fail.
 */
static int gflux_hostfs_revalidate(struct inode *dir, const struct qstr *name,
				   struct dentry *dentry, unsigned int flags)
{
	/* @name points into the walked path and is not NUL-terminated; lookup
	 * admitted only components of at most NAME_MAX bytes.
	 */
	char component[NAME_MAX + 1];
	struct inode *inode;
	struct dentry *parent;
	struct statx stx;
	long dirfd;
	int err;

	if (time_before(jiffies, READ_ONCE(dentry->d_time)))
		return 1;
	if (flags & LOOKUP_RCU)
		return -ECHILD;
	parent = dget_parent(dentry);
	dirfd = gflux_hostfs_dir_get(parent);
	if (dirfd < 0) {
		dput(parent);
		return 0;
	}
	memcpy(component, name->name, name->len);
	component[name->len] = 0;
	err = gflux_hostfs_statx(dirfd, component, 0, &stx);
	gflux_hostfs_dir_put(parent);
	dput(parent);
	inode = d_inode(dentry);
	if (!inode) {
		if (err != -ENOENT)
			return 0;
	} else {
		if (err || !gflux_hostfs_inode_test(inode, &stx))
			return 0;
		gflux_hostfs_set_attr(inode, &stx);
	}
	gflux_hostfs_dentry_expire(dentry);
	return 1;
}

const struct dentry_operations gflux_hostfs_mutable_dops = {
	.d_revalidate = gflux_hostfs_revalidate,
};

/*
 * The host process creates every host object, so a new object belongs to the
 * creating task's fsuid and fsgid, as on a local filesystem, unless the host
 * process already is that owner. Under a set-group-ID directory the host gave
 * it the directory's group.
 */
static long gflux_hostfs_chown_new(struct mnt_idmap *idmap, struct inode *dir,
				   long fd, long dirfd, const char *name)
{
	struct gflux_hostfs_super *sbi = gflux_hostfs_sb(dir->i_sb);
	uid_t uid = from_kuid(&init_user_ns, mapped_fsuid(idmap, i_user_ns(dir)));
	gid_t gid = dir->i_mode & S_ISGID ? (gid_t)-1 :
		    from_kgid(&init_user_ns, mapped_fsgid(idmap, i_user_ns(dir)));

	if (uid == sbi->host_uid && (gid == (gid_t)-1 || gid == sbi->host_gid))
		return 0;
	if (fd >= 0)
		return host_fchown(fd, uid, gid);
	return host_fchownat(dirfd, name, uid, gid,
			    AT_SYMLINK_NOFOLLOW);
}

/*
 * Finish creating @dentry in @dir: give it to the creator, load its
 * attributes from @fd when the creation opened it, else by name, and
 * instantiate it. The parent's times and link count change on the host.
 */
static int gflux_hostfs_instantiate(struct mnt_idmap *idmap, struct inode *dir,
				    struct dentry *dentry, long dirfd, long fd)
{
	const char *name = dentry->d_name.name;
	struct inode *inode;
	struct statx stx;
	long err;

	err = gflux_hostfs_chown_new(idmap, dir, fd, dirfd, name);
	if (!err)
		err = fd >= 0 ? gflux_hostfs_statx(fd, "", AT_EMPTY_PATH, &stx) :
				gflux_hostfs_statx(dirfd, name, 0, &stx);
	if (err)
		return err;
	inode = gflux_hostfs_iget(dir->i_sb, &stx);
	if (IS_ERR(inode))
		return PTR_ERR(inode);
	WRITE_ONCE(gflux_hostfs_i(dir)->attr_stale, true);
	gflux_hostfs_dentry_expire(dentry);
	d_instantiate(dentry, inode);
	return 0;
}

static int gflux_hostfs_atomic_open(struct inode *dir, struct dentry *dentry,
				    struct file *file, unsigned int flags,
				    umode_t mode)
{
	struct dentry *res = NULL;
	long dirfd, fd;
	int err;

	if (d_in_lookup(dentry)) {
		res = gflux_hostfs_lookup(dir, dentry, 0);
		if (IS_ERR(res))
			return PTR_ERR(res);
		if (res)
			dentry = res;
	}
	if (!(flags & O_CREAT) || d_really_is_positive(dentry))
		return finish_no_open(file, res);

	err = gflux_hostfs_prepare_mode(dir, &mode);
	if (err)
		goto out;
	dirfd = gflux_hostfs_dir_get(dentry->d_parent);
	if (dirfd < 0) {
		err = dirfd;
		goto out;
	}
	fd = host_openat(dirfd, dentry->d_name.name,
			  (flags & ~(O_TRUNC | O_NOCTTY | O_APPEND)) | O_CREAT | O_EXCL |
				  O_NOFOLLOW | O_CLOEXEC, mode);
	if (fd < 0) {
		err = fd;
		goto put;
	}
	err = gflux_hostfs_instantiate(file_mnt_idmap(file), dir, dentry, dirfd, fd);
	if (err) {
		host_close(fd);
		goto put;
	}
	file->f_mode |= FMODE_CREATED;
	gflux_hostfs_set_file_fd(file, fd);
	err = finish_open(file, dentry, NULL);
put:
	gflux_hostfs_dir_put(dentry->d_parent);
out:
	dput(res);
	return err;
}

enum gflux_hostfs_node {
	GFLUX_HOSTFS_MKNOD,
	GFLUX_HOSTFS_MKDIR,
	GFLUX_HOSTFS_SYMLINK,
};

/* Create @dentry in @dir on the host, then instantiate it. */
static int gflux_hostfs_make(struct mnt_idmap *idmap, struct inode *dir, struct dentry *dentry,
			     enum gflux_hostfs_node node, umode_t mode, dev_t dev,
			     const char *target)
{
	const char *name = dentry->d_name.name;
	long dirfd, err;

	if (node != GFLUX_HOSTFS_SYMLINK) {
		err = gflux_hostfs_prepare_mode(dir, &mode);
		if (err)
			return err;
	}
	dirfd = gflux_hostfs_dir_get(dentry->d_parent);
	if (dirfd < 0)
		return dirfd;
	switch (node) {
	case GFLUX_HOSTFS_MKNOD:
		err = host_mknodat(dirfd, name, mode,
				   new_encode_dev(dev));
		break;
	case GFLUX_HOSTFS_MKDIR:
		err = host_mkdirat(dirfd, name, mode);
		break;
	case GFLUX_HOSTFS_SYMLINK:
		err = host_symlinkat(target, dirfd, name);
		break;
	}
	if (!err)
		err = gflux_hostfs_instantiate(idmap, dir, dentry, dirfd, -1);
	gflux_hostfs_dir_put(dentry->d_parent);
	return err;
}

static int gflux_hostfs_mknod(struct mnt_idmap *idmap, struct inode *dir,
			     struct dentry *dentry, umode_t mode, dev_t dev)
{
	return gflux_hostfs_make(idmap, dir, dentry, GFLUX_HOSTFS_MKNOD, mode, dev, NULL);
}

static int gflux_hostfs_create(struct mnt_idmap *idmap, struct inode *dir,
			      struct dentry *dentry, umode_t mode, bool excl)
{
	return gflux_hostfs_make(idmap, dir, dentry, GFLUX_HOSTFS_MKNOD, mode | S_IFREG,
				 0, NULL);
}

static struct dentry *gflux_hostfs_mkdir(struct mnt_idmap *idmap,
					struct inode *dir, struct dentry *dentry,
					umode_t mode)
{
	return ERR_PTR(gflux_hostfs_make(idmap, dir, dentry, GFLUX_HOSTFS_MKDIR, mode,
					 0, NULL));
}

static int gflux_hostfs_symlink(struct mnt_idmap *idmap, struct inode *dir,
			       struct dentry *dentry, const char *target)
{
	return gflux_hostfs_make(idmap, dir, dentry, GFLUX_HOSTFS_SYMLINK, 0, 0, target);
}

static int gflux_hostfs_link(struct dentry *old_dentry, struct inode *dir,
			    struct dentry *dentry)
{
	struct inode *inode = d_inode(old_dentry);
	struct gflux_hostfs_at old;
	long dirfd, err;

	err = gflux_hostfs_at_get(old_dentry, &old);
	if (err)
		return err;
	dirfd = gflux_hostfs_dir_get(dentry->d_parent);
	err = dirfd;
	if (dirfd >= 0) {
		err = host_linkat(old.dirfd, old.name, dirfd,
				   dentry->d_name.name, 0);
		gflux_hostfs_dir_put(dentry->d_parent);
	}
	gflux_hostfs_at_put(&old);
	if (err)
		return err;
	inc_nlink(inode);
	inode_set_ctime_current(inode);
	WRITE_ONCE(gflux_hostfs_i(inode)->attr_stale, true);
	WRITE_ONCE(gflux_hostfs_i(dir)->attr_stale, true);
	ihold(inode);
	gflux_hostfs_dentry_expire(dentry);
	d_instantiate(dentry, inode);
	return 0;
}

static int gflux_hostfs_remove(struct inode *dir, struct dentry *dentry,
			       int flags)
{
	struct inode *inode = d_inode(dentry);
	long dirfd = gflux_hostfs_dir_get(dentry->d_parent);
	long err;

	if (dirfd < 0)
		return dirfd;
	err = host_unlinkat(dirfd, dentry->d_name.name, flags);
	gflux_hostfs_dir_put(dentry->d_parent);
	if (err)
		return err;
	if (flags & AT_REMOVEDIR)
		clear_nlink(inode);
	else
		drop_nlink(inode);
	inode_set_ctime_current(inode);
	WRITE_ONCE(gflux_hostfs_i(dir)->attr_stale, true);
	return 0;
}

static int gflux_hostfs_unlink(struct inode *dir, struct dentry *dentry)
{
	return gflux_hostfs_remove(dir, dentry, 0);
}

static int gflux_hostfs_rmdir(struct inode *dir, struct dentry *dentry)
{
	return gflux_hostfs_remove(dir, dentry, AT_REMOVEDIR);
}

static int gflux_hostfs_rename(struct mnt_idmap *idmap, struct inode *old_dir,
			      struct dentry *old_dentry, struct inode *new_dir,
			      struct dentry *new_dentry, unsigned int flags)
{
	struct inode *target = d_inode(new_dentry);
	long old_fd, new_fd, err;

	old_fd = gflux_hostfs_dir_get(old_dentry->d_parent);
	if (old_fd < 0)
		return old_fd;
	new_fd = gflux_hostfs_dir_get(new_dentry->d_parent);
	err = new_fd;
	if (new_fd >= 0) {
		err = host_renameat2(old_fd,
				   old_dentry->d_name.name, new_fd,
				   new_dentry->d_name.name, flags);
		gflux_hostfs_dir_put(new_dentry->d_parent);
	}
	gflux_hostfs_dir_put(old_dentry->d_parent);
	if (err)
		return err;
	if (target && !(flags & RENAME_EXCHANGE)) {
		if (S_ISDIR(target->i_mode))
			clear_nlink(target);
		else
			drop_nlink(target);
	}
	WRITE_ONCE(gflux_hostfs_i(old_dir)->attr_stale, true);
	WRITE_ONCE(gflux_hostfs_i(new_dir)->attr_stale, true);
	WRITE_ONCE(gflux_hostfs_i(d_inode(old_dentry))->attr_stale, true);
	return 0;
}

static int gflux_hostfs_readdir(struct file *file, struct dir_context *ctx)
{
	long fd = gflux_hostfs_file_fd(file);
	long pos;
	char *buf;
	int ret = 0;

	/*
	 * Entries read from the host past the last one emitted are dropped when
	 * the caller's buffer fills, and lseek moves only the guest position:
	 * resume the host descriptor at the cookie of the last emitted entry.
	 */
	pos = host_lseek(fd, ctx->pos, SEEK_SET);
	if (pos < 0)
		return pos;
	buf = kmalloc(GFLUX_HOSTFS_DIRBUF_SIZE, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;
	for (;;) {
		long nread = host_getdents64(fd, buf,
					  GFLUX_HOSTFS_DIRBUF_SIZE);
		unsigned long bpos = 0;

		if (nread <= 0) {
			ret = nread;
			break;
		}
		while (bpos < nread) {
			struct linux_dirent64 *d =
				(struct linux_dirent64 *)(buf + bpos);

			if (!dir_emit(ctx, d->d_name, strlen(d->d_name),
				      d->d_ino, d->d_type))
				goto out;
			ctx->pos = d->d_off;
			bpos += d->d_reclen;
		}
	}
out:
	kfree(buf);
	return ret;
}

const struct inode_operations gflux_hostfs_dir_iops = {
	.lookup = gflux_hostfs_lookup,
	.atomic_open = gflux_hostfs_atomic_open,
	.create = gflux_hostfs_create,
	.unlink = gflux_hostfs_unlink,
	.mkdir = gflux_hostfs_mkdir,
	.rmdir = gflux_hostfs_rmdir,
	.symlink = gflux_hostfs_symlink,
	.link = gflux_hostfs_link,
	.mknod = gflux_hostfs_mknod,
	.rename = gflux_hostfs_rename,
	.getattr = gflux_hostfs_getattr,
	.setattr = gflux_hostfs_setattr,
	.listxattr = gflux_hostfs_listxattr,
#ifdef CONFIG_FS_POSIX_ACL
	.get_acl = gflux_hostfs_get_acl,
	.get_inode_acl = gflux_hostfs_get_inode_acl,
	.set_acl = gflux_hostfs_set_acl,
#endif
};

const struct file_operations gflux_hostfs_dir_fops = {
	.llseek = generic_file_llseek,
	.iterate_shared = gflux_hostfs_readdir,
	.read = generic_read_dir,
	.fsync = gflux_hostfs_fsync,
	.open = gflux_hostfs_open,
	.release = gflux_hostfs_release,
};
