// SPDX-License-Identifier: GPL-2.0
/*
 * gflux_hostfs extended attributes: a pass-through handler for every
 * namespace, the POSIX ACL inode operations, and the per-inode facts that
 * keep overlayfs's private-xattr probes off the host.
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
 * The VFS applies the per-namespace access rules (user.*, trusted.*,
 * security.* and the file-type limits) before calling a handler, so one
 * handler matching every name forwards the host filesystem's own view of
 * which attributes it stores.
 */

/*
 * Namespaces whose absence the host reports per name.  A rejection is
 * remembered on the inode so overlayfs's trusted.overlay.* probes, issued
 * for every lower lookup, do not repeat the host call.  Other names are
 * not cached.
 */
enum gflux_hostfs_xattr_class {
	GFLUX_HOSTFS_XATTR_USER,
	GFLUX_HOSTFS_XATTR_TRUSTED,
	GFLUX_HOSTFS_XATTR_SECURITY,
	GFLUX_HOSTFS_XATTR_CLASSES,
};

#define GFLUX_HOSTFS_XATTR_ALL ((1u << GFLUX_HOSTFS_XATTR_CLASSES) - 1)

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
 * A descriptor for f*xattr(2), which rejects O_PATH descriptors.  Regular
 * files reuse the descriptors opened for data I/O; everything else is
 * opened for the call.  Objects a descriptor cannot be obtained for
 * (symbolic links, sockets, and objects the host refuses to reopen) report
 * xattrs as unsupported: a failed lookup probe must not fail the lookup.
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
		fd = READ_ONCE(hi->read_fd);
		if (fd >= 0)
			return fd;
		fd = READ_ONCE(hi->write_fd);
		if (fd >= 0)
			return fd;
	}
	*owned = true;
	fd = gflux_hostfs_open_host(dentry, O_RDONLY | O_NONBLOCK | O_NOCTTY);
	/*
	 * A descriptor may be impossible to get: the host mounts the export
	 * with NODEV, so a device node fails with EACCES, a socket with
	 * ENXIO, a link with ELOOP, and a mode-000 file may deny read. Report
	 * no xattrs instead: overlayfs probes xattrs on every lower lookup and
	 * an error here would fail the lookup or a copy-up.
	 */
	if (fd == -EACCES || fd == -EPERM || fd == -ENODEV || fd == -ENXIO ||
	    fd == -ELOOP)
		return -EOPNOTSUPP;
	return fd;
}

/*
 * On an export only this guest writes, an empty host list is authoritative:
 * remember it so later getxattr(2) probes, including the private ones
 * overlayfs issues for every lower lookup, fail locally.  The caller's set
 * handler holds the same lock across its host call, so the cached fact
 * cannot miss a concurrent write.
 */
static void gflux_hostfs_xattr_learn_empty(struct dentry *dentry, long fd)
{
	struct inode *inode = d_inode(dentry);
	struct gflux_hostfs_inode *hi = gflux_hostfs_i(inode);
	long len;

	if (gflux_hostfs_sb(inode->i_sb)->cache == GFLUX_HOSTFS_CACHE_MUTABLE)
		return;
	mutex_lock(&hi->xattr_lock);
	if (!READ_ONCE(hi->xattr_empty) && !READ_ONCE(hi->xattr_nonempty)) {
		len = host_flistxattr(fd, NULL, 0);
		if (len > 0)
			WRITE_ONCE(hi->xattr_nonempty, true);
		else if (len == 0)
			WRITE_ONCE(hi->xattr_empty, true);
	}
	mutex_unlock(&hi->xattr_lock);
}

static int gflux_hostfs_xattr_get(const struct xattr_handler *handler,
				  struct dentry *dentry, struct inode *inode,
				  const char *name, void *buffer, size_t size)
{
	struct gflux_hostfs_inode *hi = gflux_hostfs_i(inode);
	unsigned int class = gflux_hostfs_xattr_class(name);
	long fd, ret;
	bool owned;

	if (READ_ONCE(hi->xattr_empty))
		return -ENODATA;
	if (class < GFLUX_HOSTFS_XATTR_CLASSES &&
	    (READ_ONCE(hi->xattr_unsupported) & (1u << class)))
		return -EOPNOTSUPP;
	fd = gflux_hostfs_xattr_fd(dentry, &owned);
	if (fd < 0)
		return fd;
	ret = host_fgetxattr(fd, name, buffer, size);
	if (ret == -EOPNOTSUPP && class < GFLUX_HOSTFS_XATTR_CLASSES)
		WRITE_ONCE(hi->xattr_unsupported,
			   READ_ONCE(hi->xattr_unsupported) | (1u << class));
	else if (ret == -ENODATA)
		gflux_hostfs_xattr_learn_empty(dentry, fd);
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
	unsigned int class = gflux_hostfs_xattr_class(name);
	long fd, ret;
	bool owned;

	/* The VFS removes an attribute by calling the set handler. */
	if (!value && READ_ONCE(hi->xattr_empty))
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
			WRITE_ONCE(hi->xattr_unsupported,
				   READ_ONCE(hi->xattr_unsupported) &
				   ~(1u << class));
		if (gflux_hostfs_sb(inode->i_sb)->cache != GFLUX_HOSTFS_CACHE_MUTABLE) {
			WRITE_ONCE(hi->xattr_empty, false);
			/* After a removal the list may have become empty. */
			WRITE_ONCE(hi->xattr_nonempty, !!value);
		}
	}
	mutex_unlock(&hi->xattr_lock);
	if (owned)
		host_close(fd);
	if (ret)
		return ret;
	WRITE_ONCE(hi->attr_stale, true);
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
	char *names = NULL;
	long fd, len;
	ssize_t ret;
	bool owned;

	if (READ_ONCE(hi->xattr_empty))
		return 0;
	fd = gflux_hostfs_xattr_fd(dentry, &owned);
	if (fd < 0)
		return fd;
	mutex_lock(&hi->xattr_lock);
	len = host_flistxattr(fd, NULL, 0);
	if (len < 0) {
		if (len == -EOPNOTSUPP)
			WRITE_ONCE(hi->xattr_unsupported,
				   GFLUX_HOSTFS_XATTR_ALL);
		mutex_unlock(&hi->xattr_lock);
		ret = len;
		goto out;
	}
	if (sbi->cache != GFLUX_HOSTFS_CACHE_MUTABLE) {
		if (len > 0)
			WRITE_ONCE(hi->xattr_nonempty, true);
		else
			WRITE_ONCE(hi->xattr_empty, true);
	}
	if (len > 0) {
		names = kmalloc(len, GFP_KERNEL);
		if (!names) {
			mutex_unlock(&hi->xattr_lock);
			ret = -ENOMEM;
			goto out;
		}
		len = host_flistxattr(fd, names, len);
		if (len < 0) {
			mutex_unlock(&hi->xattr_lock);
			ret = len;
			goto out_free;
		}
	}
	mutex_unlock(&hi->xattr_lock);
	ret = gflux_hostfs_xattr_list_copy(names, len, list, size);
out_free:
	kfree(names);
out:
	if (owned)
		host_close(fd);
	return ret;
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

#ifdef CONFIG_FS_POSIX_ACL
/*
 * Read one POSIX ACL from the host.  ENODATA and EOPNOTSUPP both mean the
 * host object has no such ACL; the VFS rejects ACLs on symbolic links
 * before this point.
 */
static struct posix_acl *gflux_hostfs_acl_read(struct dentry *dentry, int type)
{
	struct inode *inode = d_inode(dentry);
	struct gflux_hostfs_inode *hi = gflux_hostfs_i(inode);
	const char *name = posix_acl_xattr_name(type);
	struct posix_acl *acl;
	void *value;
	long fd, len;
	bool owned;

	if (READ_ONCE(hi->xattr_empty))
		return NULL;
	fd = gflux_hostfs_xattr_fd(dentry, &owned);
	if (fd < 0)
		return fd == -EOPNOTSUPP ? NULL : ERR_PTR(fd);
	/* The two host calls must see one value; set_acl() takes this lock. */
	mutex_lock(&hi->xattr_lock);
	len = host_fgetxattr(fd, name, NULL, 0);
	if (len > 0) {
		value = kmalloc(len, GFP_KERNEL);
		if (!value) {
			acl = ERR_PTR(-ENOMEM);
		} else {
			len = host_fgetxattr(fd, name, value, len);
			if (len < 0)
				acl = (len == -ENODATA ||
				       len == -EOPNOTSUPP) ? NULL : ERR_PTR(len);
			else if (len == 0)
				acl = NULL;
			else
				acl = posix_acl_from_xattr(&init_user_ns,
							   value, len);
			kfree(value);
		}
	} else if (len == 0 || len == -ENODATA || len == -EOPNOTSUPP) {
		acl = NULL;
	} else {
		acl = ERR_PTR(len);
	}
	mutex_unlock(&hi->xattr_lock);
	if (owned)
		host_close(fd);
	return acl;
}

struct posix_acl *gflux_hostfs_get_acl(struct mnt_idmap *idmap,
				       struct dentry *dentry, int type)
{
	return gflux_hostfs_acl_read(dentry, type);
}

/*
 * The permission path has an inode but no dentry; any alias locates the
 * host object.  Without one (an unlinked inode) report no ACL and let the
 * mode bits decide, as the file no longer has a host name.
 */
struct posix_acl *gflux_hostfs_get_inode_acl(struct inode *inode, int type,
					     bool rcu)
{
	struct posix_acl *acl;
	struct dentry *dentry;

	if (rcu)
		return ERR_PTR(-ECHILD);
	dentry = d_find_alias(inode);
	if (!dentry)
		return NULL;
	acl = gflux_hostfs_acl_read(dentry, type);
	dput(dentry);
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
	if (!err && gflux_hostfs_sb(inode->i_sb)->cache != GFLUX_HOSTFS_CACHE_MUTABLE) {
		/* The host may have dropped a redundant ACL. */
		WRITE_ONCE(hi->xattr_empty, false);
		WRITE_ONCE(hi->xattr_nonempty, false);
	}
	mutex_unlock(&hi->xattr_lock);
	if (!err) {
		struct statx stx;

		/* The host may have folded the ACL into the mode bits. */
		if (!gflux_hostfs_statx(fd, "", AT_EMPTY_PATH, &stx))
			gflux_hostfs_set_attr(inode, &stx);
		set_cached_acl(inode, type, acl);
	}
	if (owned)
		host_close(fd);
out:
	kfree(value);
	return err;
}
#endif /* CONFIG_FS_POSIX_ACL */

static const struct xattr_handler gflux_hostfs_xattr_handler = {
	.prefix = "",	/* match any name; the VFS checks the namespaces */
	.get = gflux_hostfs_xattr_get,
	.set = gflux_hostfs_xattr_set,
};

const struct xattr_handler * const gflux_hostfs_xattr_handlers[] = {
	&gflux_hostfs_xattr_handler,
	NULL,
};
