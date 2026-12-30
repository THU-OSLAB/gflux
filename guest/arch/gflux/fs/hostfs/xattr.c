// SPDX-License-Identifier: GPL-2.0
/*
 * gflux_hostfs extended attributes: a pass-through handler for every
 * namespace, the POSIX ACL inode operations, and the per-mount / per-inode
 * negative caches that keep overlayfs's xattr probes off the host.
 */
#include <asm/host_call.h>
#include <linux/capability.h>
#include <linux/dcache.h>
#include <linux/errno.h>
#include <linux/fcntl.h>
#include <linux/fs.h>
#include <linux/posix_acl.h>
#include <linux/posix_acl_xattr.h>
#include <linux/slab.h>
#include <linux/stat.h>
#include <linux/string.h>
#include <linux/xattr.h>
#include "hostfs.h"

/*
 * The VFS applies per-namespace access rules (user.*, trusted.*, security.*
 * and file-type limits) before invoking a handler, so one catch-all handler
 * forwards the host filesystem's view of stored attributes.
 *
 * Host EOPNOTSUPP rejections (e.g. trusted.* without host CAP_SYS_ADMIN, or a
 * host filesystem without xattr support) are cached per superblock in
 * sbi->xattr_unsupported so overlayfs's trusted.overlay.* probes do not incur
 * an openat+fgetxattr+close storm on every lower inode.
 */
enum gflux_hostfs_xattr_class {
	GFLUX_HOSTFS_XATTR_USER,
	GFLUX_HOSTFS_XATTR_TRUSTED,
	GFLUX_HOSTFS_XATTR_SECURITY,
	GFLUX_HOSTFS_XATTR_CLASSES,
};

#define GFLUX_HOSTFS_XATTR_ALL ((1u << GFLUX_HOSTFS_XATTR_CLASSES) - 1)
#define GFLUX_HOSTFS_XATTR_RETRIES 4

static unsigned int gflux_hostfs_xattr_class(const char *name)
{
	if (!strncmp(name, XATTR_USER_PREFIX, XATTR_USER_PREFIX_LEN))
		return GFLUX_HOSTFS_XATTR_USER;
	if (!strncmp(name, XATTR_TRUSTED_PREFIX, XATTR_TRUSTED_PREFIX_LEN))
		return GFLUX_HOSTFS_XATTR_TRUSTED;
	if (!strncmp(name, XATTR_SECURITY_PREFIX, XATTR_SECURITY_PREFIX_LEN))
		return GFLUX_HOSTFS_XATTR_SECURITY;
	return GFLUX_HOSTFS_XATTR_CLASSES;
}

/*
 * Obtain a host descriptor usable with f*xattr(2) (which rejects O_PATH fds).
 * Regular files reuse cached mmap backing descriptors when available; other
 * objects are opened for the call (sets *@owned = true so caller closes it).
 * Objects that cannot be opened (symlinks, sockets, devices under NODEV, or
 * mode-000 files) report -EOPNOTSUPP so overlayfs lower probes never fail.
 */
static long gflux_hostfs_xattr_fd(struct dentry *dentry, bool *owned)
{
	struct inode *inode = d_inode(dentry);
	struct gflux_hostfs_inode *hi = gflux_hostfs_i(inode);
	long fd;

	*owned = false;
	if (S_ISLNK(inode->i_mode))
		return -EOPNOTSUPP;
	if (S_ISREG(inode->i_mode)) {
		fd = gflux_hostfs_inode_fd(hi);
		if (fd >= 0)
			return fd;
	}
	*owned = true;
	fd = gflux_hostfs_open_host(dentry, O_RDONLY | O_NONBLOCK | O_NOCTTY);
	if (fd == -EACCES || fd == -EPERM || fd == -ENODEV || fd == -ENXIO ||
	    fd == -ELOOP)
		return -EOPNOTSUPP;
	return fd;
}

/*
 * Probe and allocate a buffer for host_flistxattr() (@name == NULL) or
 * host_fgetxattr() (@name != NULL), retrying on -ERANGE if the attribute grows
 * between the size probe and the read.  Caller holds hi->xattr_lock.
 * Returns > 0 with a caller-owned buffer in *@out, 0 if empty (*@out NULL),
 * or a negative errno (*@out NULL).
 */
static ssize_t gflux_hostfs_xattr_read_alloc(long fd, const char *name,
					     void **out)
{
	unsigned int tries;
	long len = -ERANGE;

	*out = NULL;
	for (tries = 0; tries < GFLUX_HOSTFS_XATTR_RETRIES; tries++) {
		void *buf;

		len = name ? host_fgetxattr(fd, name, NULL, 0) :
			     host_flistxattr(fd, NULL, 0);
		if (len <= 0)
			return len;
		buf = kmalloc(len, GFP_KERNEL);
		if (!buf)
			return -ENOMEM;
		len = name ? host_fgetxattr(fd, name, buf, len) :
			     host_flistxattr(fd, buf, len);
		if (len > 0) {
			*out = buf;
			return len;
		}
		kfree(buf);
		if (len != -ERANGE)
			return len;
	}
	return len;
}

/*
 * On EXCLUSIVE and IMMUTABLE exports, an empty host xattr list is
 * authoritative until this guest writes an xattr (serialized by xattr_lock).
 */
static void gflux_hostfs_xattr_learn_empty(struct inode *inode, long fd)
{
	struct gflux_hostfs_inode *hi = gflux_hostfs_i(inode);
	long len;

	if (gflux_hostfs_sb(inode->i_sb)->cache == GFLUX_HOSTFS_CACHE_MUTABLE)
		return;
	mutex_lock(&hi->xattr_lock);
	if (READ_ONCE(hi->xattr_state) == GFLUX_XATTR_UNKNOWN) {
		len = host_flistxattr(fd, NULL, 0);
		if (len > 0)
			WRITE_ONCE(hi->xattr_state, GFLUX_XATTR_NONEMPTY);
		else if (len == 0)
			WRITE_ONCE(hi->xattr_state, GFLUX_XATTR_EMPTY);
	}
	mutex_unlock(&hi->xattr_lock);
}

static int gflux_hostfs_xattr_get(const struct xattr_handler *handler,
				  struct dentry *dentry, struct inode *inode,
				  const char *name, void *buffer, size_t size)
{
	struct gflux_hostfs_inode *hi = gflux_hostfs_i(inode);
	struct gflux_hostfs_super *sbi = gflux_hostfs_sb(inode->i_sb);
	unsigned int class = gflux_hostfs_xattr_class(name);
	long fd, ret;
	bool owned;

	if (class < GFLUX_HOSTFS_XATTR_CLASSES &&
	    (atomic_read(&sbi->xattr_unsupported) & (1u << class)))
		return -EOPNOTSUPP;
	if (READ_ONCE(hi->xattr_state) == GFLUX_XATTR_EMPTY)
		return -ENODATA;
	fd = gflux_hostfs_xattr_fd(dentry, &owned);
	if (fd < 0)
		return fd;
	ret = host_fgetxattr(fd, name, buffer, size);
	if (ret == -EOPNOTSUPP && class < GFLUX_HOSTFS_XATTR_CLASSES)
		atomic_or(1u << class, &sbi->xattr_unsupported);
	else if (ret == -ENODATA)
		gflux_hostfs_xattr_learn_empty(inode, fd);
	if (owned)
		host_close(fd);
	return ret;
}

static int gflux_hostfs_xattr_set(const struct xattr_handler *handler,
				  struct mnt_idmap *idmap,
				  struct dentry *dentry, struct inode *inode,
				  const char *name, const void *value,
				  size_t size, int flags)
{
	struct gflux_hostfs_inode *hi = gflux_hostfs_i(inode);
	struct gflux_hostfs_super *sbi = gflux_hostfs_sb(inode->i_sb);
	unsigned int class = gflux_hostfs_xattr_class(name);
	long fd, ret;
	bool owned;

	/* The VFS removes an attribute by calling the set handler with NULL. */
	if (!value && READ_ONCE(hi->xattr_state) == GFLUX_XATTR_EMPTY)
		return -ENODATA;
	fd = gflux_hostfs_xattr_fd(dentry, &owned);
	if (fd < 0)
		return fd;
	mutex_lock(&hi->xattr_lock);
	if (value)
		ret = host_fsetxattr(fd, name, value, size, flags);
	else
		ret = host_fremovexattr(fd, name);
	if (!ret) {
		if (value && class < GFLUX_HOSTFS_XATTR_CLASSES)
			atomic_andnot(1u << class, &sbi->xattr_unsupported);
		if (sbi->cache != GFLUX_HOSTFS_CACHE_MUTABLE)
			/* Removal may leave the object with no xattrs. */
			WRITE_ONCE(hi->xattr_state, value ?
				   GFLUX_XATTR_NONEMPTY : GFLUX_XATTR_UNKNOWN);
	}
	mutex_unlock(&hi->xattr_lock);
	if (owned)
		host_close(fd);
	if (ret)
		return ret;
	gflux_hostfs_attr_invalidate(inode);
	return 0;
}

/*
 * vfs_listxattr() does not apply xattr_permission(), so the filesystem must
 * hide trusted.* names from callers without CAP_SYS_ADMIN, as ext4 does.
 */
static ssize_t gflux_hostfs_xattr_list_copy(const char *names, size_t len,
					    char *list, size_t size)
{
	bool trusted = capable(CAP_SYS_ADMIN);
	size_t used = 0;

	while (len) {
		size_t name_len = strnlen(names, len) + 1;

		if (name_len > len)
			return -EIO;
		len -= name_len;
		if (!trusted && !strncmp(names, XATTR_TRUSTED_PREFIX,
					 XATTR_TRUSTED_PREFIX_LEN))
			goto next;
		if (list) {
			if (name_len > size - used)
				return -ERANGE;
			memcpy(list + used, names, name_len);
		}
		used += name_len;
next:
		names += name_len;
	}
	return used;
}

ssize_t gflux_hostfs_listxattr(struct dentry *dentry, char *list, size_t size)
{
	struct inode *inode = d_inode(dentry);
	struct gflux_hostfs_inode *hi = gflux_hostfs_i(inode);
	struct gflux_hostfs_super *sbi = gflux_hostfs_sb(inode->i_sb);
	void *names;
	ssize_t len;
	long fd;
	bool owned;

	if (READ_ONCE(hi->xattr_state) == GFLUX_XATTR_EMPTY)
		return 0;
	fd = gflux_hostfs_xattr_fd(dentry, &owned);
	if (fd < 0)
		return fd;
	mutex_lock(&hi->xattr_lock);
	len = gflux_hostfs_xattr_read_alloc(fd, NULL, &names);
	if (len == -EOPNOTSUPP)
		atomic_or(GFLUX_HOSTFS_XATTR_ALL, &sbi->xattr_unsupported);
	else if (len >= 0 && sbi->cache != GFLUX_HOSTFS_CACHE_MUTABLE)
		WRITE_ONCE(hi->xattr_state,
			   len > 0 ? GFLUX_XATTR_NONEMPTY : GFLUX_XATTR_EMPTY);
	mutex_unlock(&hi->xattr_lock);
	if (owned)
		host_close(fd);
	if (len > 0) {
		len = gflux_hostfs_xattr_list_copy(names, len, list, size);
		kfree(names);
	}
	return len;
}

/*
 * A POSIX-ACL filesystem performs umask stripping and default-ACL
 * inheritance in posix_acl_create(); the VFS defers both to it.  The host
 * filesystem applies the same directory default ACL when it creates the
 * object, so only the resulting mode is needed here.
 */
int gflux_hostfs_prepare_mode(struct inode *dir, umode_t *mode)
{
	struct posix_acl *default_acl, *acl;
	int err;

	if (!IS_POSIXACL(dir))
		return 0;
	err = posix_acl_create(dir, mode, &default_acl, &acl);
	if (err)
		return err;
	posix_acl_release(default_acl);
	posix_acl_release(acl);
	return 0;
}

/*
 * Read one POSIX ACL from host descriptor @fd.  ENODATA and EOPNOTSUPP both
 * mean the object has no such ACL.
 */
static struct posix_acl *gflux_hostfs_acl_read_fd(struct inode *inode, long fd,
						  int type)
{
	struct gflux_hostfs_inode *hi = gflux_hostfs_i(inode);
	struct posix_acl *acl;
	void *value;
	ssize_t len;

	/* The two host calls must see one value; set_acl() takes this lock. */
	mutex_lock(&hi->xattr_lock);
	len = gflux_hostfs_xattr_read_alloc(fd, posix_acl_xattr_name(type), &value);
	mutex_unlock(&hi->xattr_lock);
	if (len > 0) {
		acl = posix_acl_from_xattr(&init_user_ns, value, len);
		kfree(value);
		return acl;
	}
	if (len == 0 || len == -ENODATA || len == -EOPNOTSUPP)
		return NULL;
	return ERR_PTR(len);
}

/*
 * Fetch POSIX ACL @type for @inode.  Any alias dentry locates the host object;
 * if the inode is unlinked, fall back to a cached backing fd if open, else
 * report no ACL and let the mode bits decide.
 */
struct posix_acl *gflux_hostfs_get_inode_acl(struct inode *inode, int type,
					     bool rcu)
{
	struct gflux_hostfs_inode *hi = gflux_hostfs_i(inode);
	struct posix_acl *acl;
	struct dentry *dentry;
	bool owned = false;
	long fd;

	if (rcu)
		return ERR_PTR(-ECHILD);
	if (READ_ONCE(hi->xattr_state) == GFLUX_XATTR_EMPTY)
		return NULL;
	dentry = d_find_alias(inode);
	if (dentry) {
		fd = gflux_hostfs_xattr_fd(dentry, &owned);
		dput(dentry);
		if (fd < 0)
			return fd == -EOPNOTSUPP ? NULL : ERR_PTR(fd);
	} else {
		fd = gflux_hostfs_inode_fd(hi);
		if (fd < 0)
			return NULL;
	}
	acl = gflux_hostfs_acl_read_fd(inode, fd, type);
	if (owned)
		host_close(fd);
	return acl;
}

int gflux_hostfs_set_acl(struct mnt_idmap *idmap, struct dentry *dentry,
			 struct posix_acl *acl, int type)
{
	struct inode *inode = d_inode(dentry);
	struct gflux_hostfs_inode *hi = gflux_hostfs_i(inode);
	const char *name = posix_acl_xattr_name(type);
	void *value = NULL;
	size_t size = 0;
	bool owned;
	long fd, err;

	if (acl) {
		value = posix_acl_to_xattr(&init_user_ns, acl, &size,
					   GFP_KERNEL);
		if (!value)
			return -ENOMEM;
	}
	fd = gflux_hostfs_xattr_fd(dentry, &owned);
	if (fd < 0) {
		err = fd;
		goto out;
	}
	mutex_lock(&hi->xattr_lock);
	if (acl) {
		err = host_fsetxattr(fd, name, value, size, 0);
	} else {
		err = host_fremovexattr(fd, name);
		/* The ACL path removes a missing ACL successfully. */
		if (err == -ENODATA)
			err = 0;
	}
	if (!err && gflux_hostfs_sb(inode->i_sb)->cache != GFLUX_HOSTFS_CACHE_MUTABLE)
		/* The host may have dropped a redundant ACL. */
		WRITE_ONCE(hi->xattr_state, GFLUX_XATTR_UNKNOWN);
	mutex_unlock(&hi->xattr_lock);
	if (!err) {
		struct statx stx;

		/* The host may have folded the ACL into the mode bits. */
		if (!gflux_hostfs_statx(fd, "", AT_EMPTY_PATH, &stx))
			gflux_hostfs_set_attr(inode, &stx);
		else
			gflux_hostfs_attr_invalidate(inode);
		set_cached_acl(inode, type, acl);
	}
	if (owned)
		host_close(fd);
out:
	kfree(value);
	return err;
}

static const struct xattr_handler gflux_hostfs_xattr_handler = {
	.prefix = "",	/* match any name; the VFS checks the namespaces */
	.get = gflux_hostfs_xattr_get,
	.set = gflux_hostfs_xattr_set,
};

const struct xattr_handler * const gflux_hostfs_xattr_handlers[] = {
	&gflux_hostfs_xattr_handler,
	NULL,
};
