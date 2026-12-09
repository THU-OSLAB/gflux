// SPDX-License-Identifier: GPL-2.0
/*
 * gflux_hostfs: host files for a guest kernel that runs inside the host
 * process. Every host call is a single-component *at() system call relative
 * to a held directory descriptor: the guest resolves names and symbolic links
 * itself, and the host never walks a path outside an export.
 */
#include "../syscall.h"
#include <linux/cred.h>
#include <linux/dcache.h>
#include <linux/falloc.h>
#include <linux/fcntl.h>
#include <linux/fs.h>
#include <linux/fs_context.h>
#include <linux/fs_parser.h>
#include <linux/highmem.h>
#include <linux/init.h>
#include <linux/magic.h>
#include <linux/module.h>
#include <linux/namei.h>
#include <linux/openat2.h>
#include <linux/pagemap.h>
#include <linux/slab.h>
#include <linux/stat.h>
#include <linux/statfs.h>
#include <linux/dirent.h>
#include <linux/string.h>
#include <linux/uio.h>
#include <linux/writeback.h>
#include <asm/hostfs.h>
#include <asm/unistd.h>

#define GFLUX_HOSTFS_NAME "gflux_hostfs"
#define GFLUX_HOSTFS_DIRBUF_SIZE 4096
#define GFLUX_HOSTFS_DIRECT_IO_ALIGN 512
#define GFLUX_HOSTFS_MAX_EXPORTS 80
#define GFLUX_HOSTFS_TAG_MAX 64
/* Directory descriptors held for unused directories, across all mounts. */
#define GFLUX_HOSTFS_DIR_FDS 1024
/* Attribute and dentry lifetime on exports the host may change. */
#define GFLUX_HOSTFS_TTL HZ
#define GFLUX_HOSTFS_STATX (STATX_BASIC_STATS | STATX_MNT_ID)

/*
 * Exports the bootstrap registered: each tag names the inherited host
 * descriptor of a detached mount tree. Each export is mounted once, by the
 * bootstrap or by init; afterwards no task reaches the descriptor through a
 * mount, so a workload with CAP_SYS_ADMIN cannot mount host files.
 */
struct gflux_hostfs_export {
	char tag[GFLUX_HOSTFS_TAG_MAX];
	int fd;
	bool shared;
	bool mounted;
};

static struct gflux_hostfs_export gflux_hostfs_exports[GFLUX_HOSTFS_MAX_EXPORTS];
static unsigned int gflux_hostfs_nr_exports;
static DEFINE_MUTEX(gflux_hostfs_exports_lock);
static bool gflux_hostfs_sealed;

/* The bootstrap has executed init: no further export can be registered. */
void gflux_hostfs_seal(void)
{
	WRITE_ONCE(gflux_hostfs_sealed, true);
}

/*
 * @shared: the host or another sandbox may change the export, so dentries
 * and attributes expire after GFLUX_HOSTFS_TTL; otherwise this guest is the
 * only writer and its caches are authoritative.
 */
struct gflux_hostfs_super {
	int fd;
	bool shared;
	uid_t host_uid;
	gid_t host_gid;
};

static struct gflux_hostfs_super *gflux_hostfs_sb(struct super_block *sb)
{
	return sb->s_fs_info;
}

/*
 * A directory holds an O_PATH descriptor while it is in use or among the
 * GFLUX_HOSTFS_DIR_FDS most recently used; files hold none and are reached
 * through their parent. Regular files keep backing descriptors for page-cache
 * reads and writeback after the last application descriptor has closed.
 */
struct gflux_hostfs_inode {
	struct inode inode;
	u64 mnt_id;
	unsigned long attr_expire;
	bool attr_stale;
	const char *link;
	int dir_fd;
	unsigned int dir_users;
	struct list_head dir_lru;
	struct mutex open_lock;
	int read_fd;
	int write_fd;
};

static struct gflux_hostfs_inode *gflux_hostfs_i(struct inode *inode)
{
	return container_of(inode, struct gflux_hostfs_inode, inode);
}

static LIST_HEAD(gflux_hostfs_dir_lru);
static DEFINE_SPINLOCK(gflux_hostfs_dir_lock);
static unsigned int gflux_hostfs_nr_dir_fds;

static const struct address_space_operations gflux_hostfs_aops;
static const struct inode_operations gflux_hostfs_file_iops;
static const struct inode_operations gflux_hostfs_dir_iops;
static const struct inode_operations gflux_hostfs_symlink_iops;
static const struct file_operations gflux_hostfs_file_fops;
static const struct file_operations gflux_hostfs_dir_fops;

/* A file's host descriptor is stored offset by one so that zero means none. */
static long gflux_hostfs_file_fd(struct file *file)
{
	return (long)file->private_data - 1;
}

static void gflux_hostfs_set_file_fd(struct file *file, long fd)
{
	file->private_data = (void *)(fd + 1);
}

static struct inode *gflux_hostfs_alloc_inode(struct super_block *sb)
{
	struct gflux_hostfs_inode *hi = kzalloc(sizeof(*hi), GFP_KERNEL);

	if (!hi)
		return NULL;
	inode_init_once(&hi->inode);
	mutex_init(&hi->open_lock);
	INIT_LIST_HEAD(&hi->dir_lru);
	hi->dir_fd = hi->read_fd = hi->write_fd = -1;
	return &hi->inode;
}

static void gflux_hostfs_free_inode(struct inode *inode)
{
	kfree(gflux_hostfs_i(inode)->link);
	kfree(gflux_hostfs_i(inode));
}

static void gflux_hostfs_expire(struct inode *inode)
{
	struct gflux_hostfs_inode *hi = gflux_hostfs_i(inode);

	hi->attr_stale = false;
	if (gflux_hostfs_sb(inode->i_sb)->shared)
		hi->attr_expire = jiffies + GFLUX_HOSTFS_TTL;
}

static bool gflux_hostfs_attr_valid(struct inode *inode)
{
	struct gflux_hostfs_inode *hi = gflux_hostfs_i(inode);

	return !READ_ONCE(hi->attr_stale) &&
	       (!gflux_hostfs_sb(inode->i_sb)->shared ||
		time_before(jiffies, READ_ONCE(hi->attr_expire)));
}

/* Load host attributes; drop clean cached pages the host has changed. */
static void gflux_hostfs_set_attr(struct inode *inode, const struct statx *stx)
{
	struct timespec64 mtime = inode_get_mtime(inode);
	bool invalidate = S_ISREG(READ_ONCE(inode->i_mode)) &&
		inode->i_mapping->nrpages &&
		(mtime.tv_sec != stx->stx_mtime.tv_sec ||
		 mtime.tv_nsec != stx->stx_mtime.tv_nsec ||
		 i_size_read(inode) != stx->stx_size);

	/* Page invalidation may sleep, so do it before taking i_lock. */
	if (invalidate)
		invalidate_mapping_pages(inode->i_mapping, 0, -1);
	spin_lock(&inode->i_lock);
	inode->i_mode = stx->stx_mode;
	inode->i_uid = make_kuid(&init_user_ns, stx->stx_uid);
	inode->i_gid = make_kgid(&init_user_ns, stx->stx_gid);
	set_nlink(inode, stx->stx_nlink);
	i_size_write(inode, stx->stx_size);
	inode->i_blocks = stx->stx_blocks;
	inode_set_atime(inode, stx->stx_atime.tv_sec, stx->stx_atime.tv_nsec);
	inode_set_mtime(inode, stx->stx_mtime.tv_sec, stx->stx_mtime.tv_nsec);
	inode_set_ctime(inode, stx->stx_ctime.tv_sec, stx->stx_ctime.tv_nsec);
	gflux_hostfs_expire(inode);
	spin_unlock(&inode->i_lock);
}

static int gflux_hostfs_inode_test(struct inode *inode, void *data)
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
	return 0;
}

/* Inodes are keyed by host mount and inode number, and by file type. */
static struct inode *gflux_hostfs_iget(struct super_block *sb,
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

static int gflux_hostfs_statx(int dirfd, const char *name, int flags,
			      struct statx *stx)
{
	return host_syscall(__NR_statx, dirfd, name,
			    flags | AT_SYMLINK_NOFOLLOW | AT_STATX_SYNC_AS_STAT,
			    GFLUX_HOSTFS_STATX, stx);
}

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
	fd = host_syscall(__NR_openat2, gflux_hostfs_sb(dentry->d_sb)->fd,
			  path + 1, &how, sizeof(how));
	__putname(buf);
	if (fd < 0)
		return fd;
	if (gflux_hostfs_statx(fd, "", AT_EMPTY_PATH, &stx) ||
	    !gflux_hostfs_inode_test(inode, &stx)) {
		host_syscall(__NR_close, fd);
		return -ESTALE;
	}
	return fd;
}

/*
 * Return the host descriptor of directory @dentry with a use reference; the
 * least recently used unreferenced descriptors beyond the limit are closed.
 */
static long gflux_hostfs_dir_get(struct dentry *dentry)
{
	struct gflux_hostfs_inode *hi = gflux_hostfs_i(d_inode(dentry));
	struct gflux_hostfs_inode *victim, *next;
	int closing[8], nr_closing = 0;
	long fd;

	if (IS_ROOT(dentry))
		return gflux_hostfs_sb(dentry->d_sb)->fd;
	spin_lock(&gflux_hostfs_dir_lock);
	if (hi->dir_fd >= 0) {
		hi->dir_users++;
		list_move_tail(&hi->dir_lru, &gflux_hostfs_dir_lru);
		fd = hi->dir_fd;
		spin_unlock(&gflux_hostfs_dir_lock);
		return fd;
	}
	spin_unlock(&gflux_hostfs_dir_lock);

	fd = gflux_hostfs_dir_open(dentry);
	if (fd < 0)
		return fd;
	spin_lock(&gflux_hostfs_dir_lock);
	if (hi->dir_fd >= 0) {
		closing[nr_closing++] = fd;
		fd = hi->dir_fd;
		list_move_tail(&hi->dir_lru, &gflux_hostfs_dir_lru);
	} else {
		hi->dir_fd = fd;
		list_add_tail(&hi->dir_lru, &gflux_hostfs_dir_lru);
		gflux_hostfs_nr_dir_fds++;
	}
	hi->dir_users++;
	list_for_each_entry_safe(victim, next, &gflux_hostfs_dir_lru, dir_lru) {
		if (gflux_hostfs_nr_dir_fds <= GFLUX_HOSTFS_DIR_FDS ||
		    nr_closing == ARRAY_SIZE(closing))
			break;
		if (victim->dir_users)
			continue;
		closing[nr_closing++] = victim->dir_fd;
		victim->dir_fd = -1;
		list_del_init(&victim->dir_lru);
		gflux_hostfs_nr_dir_fds--;
	}
	spin_unlock(&gflux_hostfs_dir_lock);
	while (nr_closing)
		host_syscall(__NR_close, closing[--nr_closing]);
	return fd;
}

static void gflux_hostfs_dir_put(struct dentry *dentry)
{
	if (IS_ROOT(dentry))
		return;
	spin_lock(&gflux_hostfs_dir_lock);
	gflux_hostfs_i(d_inode(dentry))->dir_users--;
	spin_unlock(&gflux_hostfs_dir_lock);
}

/*
 * Host location of a dentry: its parent directory's descriptor and its own
 * name, or the export descriptor with AT_EMPTY_PATH for the export root.
 */
struct gflux_hostfs_at {
	struct dentry *parent;
	struct name_snapshot snapshot;
	const char *name;
	long dirfd;
	int empty;
};

static int gflux_hostfs_at_get(struct dentry *dentry, struct gflux_hostfs_at *at)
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

static void gflux_hostfs_at_put(struct gflux_hostfs_at *at)
{
	if (!at->parent)
		return;
	release_dentry_name_snapshot(&at->snapshot);
	gflux_hostfs_dir_put(at->parent);
	dput(at->parent);
}

/*
 * Open @dentry on the host. A file export's root is reopened via its proc
 * link, which must be followed: it names the exported object itself, and
 * O_NOFOLLOW on it fails with ELOOP. A name below the root is not followed.
 */
static long gflux_hostfs_open_host(struct dentry *dentry, int flags)
{
	struct gflux_hostfs_at at;
	char proc[32];
	long fd;

	flags |= O_CLOEXEC;
	if (d_is_dir(dentry)) {
		long dirfd = gflux_hostfs_dir_get(dentry);

		if (dirfd < 0)
			return dirfd;
		fd = host_syscall(__NR_openat, dirfd, ".", flags | O_DIRECTORY, 0);
		gflux_hostfs_dir_put(dentry);
		return fd;
	}
	if (IS_ROOT(dentry)) {
		snprintf(proc, sizeof(proc), "/proc/self/fd/%d",
			 gflux_hostfs_sb(dentry->d_sb)->fd);
		return host_syscall(__NR_openat, AT_FDCWD, proc, flags, 0);
	}
	fd = gflux_hostfs_at_get(dentry, &at);
	if (fd)
		return fd;
	fd = host_syscall(__NR_openat, at.dirfd, at.name, flags | O_NOFOLLOW, 0);
	gflux_hostfs_at_put(&at);
	return fd;
}

/* Reload attributes of a linked dentry from the host. */
static int gflux_hostfs_refresh(struct dentry *dentry)
{
	struct inode *inode = d_inode(dentry);
	struct gflux_hostfs_at at;
	struct statx stx;
	int err;

	if (d_unhashed(dentry))
		return 0;
	err = gflux_hostfs_at_get(dentry, &at);
	if (err)
		return err;
	err = gflux_hostfs_statx(at.dirfd, at.name, at.empty, &stx);
	gflux_hostfs_at_put(&at);
	if (err)
		return err;
	if (gflux_hostfs_inode_test(inode, &stx))
		gflux_hostfs_set_attr(inode, &stx);
	return 0;
}

static int gflux_hostfs_getattr(struct mnt_idmap *idmap, const struct path *path,
			       struct kstat *stat, u32 request_mask,
			       unsigned int flags)
{
	struct inode *inode = d_inode(path->dentry);

	if ((flags & AT_STATX_SYNC_TYPE) == AT_STATX_FORCE_SYNC ||
	    ((flags & AT_STATX_SYNC_TYPE) != AT_STATX_DONT_SYNC &&
	     !gflux_hostfs_attr_valid(inode)))
		gflux_hostfs_refresh(path->dentry);
	generic_fillattr(&nop_mnt_idmap, request_mask, inode, stat);
	return 0;
}

static int gflux_hostfs_setattr(struct mnt_idmap *idmap, struct dentry *dentry,
			       struct iattr *attr)
{
	struct inode *inode = d_inode(dentry);
	unsigned int valid = attr->ia_valid;
	struct gflux_hostfs_at at;
	long err;

	err = setattr_prepare(&nop_mnt_idmap, dentry, attr);
	if (err)
		return err;
	err = gflux_hostfs_at_get(dentry, &at);
	if (err)
		return err;

	if (valid & ATTR_MODE) {
		err = host_syscall(__NR_fchmodat2, at.dirfd, at.name,
				   attr->ia_mode, at.empty);
		if (err)
			goto out;
	}
	if (valid & (ATTR_UID | ATTR_GID)) {
		uid_t uid = valid & ATTR_UID ?
				    from_kuid(&init_user_ns, attr->ia_uid) : -1;
		gid_t gid = valid & ATTR_GID ?
				    from_kgid(&init_user_ns, attr->ia_gid) : -1;

		err = host_syscall(__NR_fchownat, at.dirfd, at.name, uid, gid,
				   AT_SYMLINK_NOFOLLOW | at.empty);
		if (err)
			goto out;
	}
	if (valid & ATTR_SIZE) {
		long fd = -1;

		err = filemap_write_and_wait(inode->i_mapping);
		if (err)
			goto out;
		if ((valid & ATTR_FILE) && attr->ia_file)
			err = host_syscall(__NR_ftruncate,
					   gflux_hostfs_file_fd(attr->ia_file),
					   attr->ia_size);
		else if ((fd = gflux_hostfs_open_host(dentry, O_WRONLY)) < 0)
			err = fd;
		else
			err = host_syscall(__NR_ftruncate, fd, attr->ia_size);
		if (fd >= 0)
			host_syscall(__NR_close, fd);
		if (err)
			goto out;
		truncate_setsize(inode, attr->ia_size);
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
		err = host_syscall(__NR_utimensat, at.dirfd, at.name, ts,
				   AT_SYMLINK_NOFOLLOW | at.empty);
		if (err)
			goto out;
	}
	setattr_copy(&nop_mnt_idmap, inode, attr);
	/* The host stamped its own ctime. */
	WRITE_ONCE(gflux_hostfs_i(inode)->attr_stale, true);
out:
	gflux_hostfs_at_put(&at);
	return err;
}

static int gflux_hostfs_cache_fd(struct dentry *dentry, fmode_t mode)
{
	struct gflux_hostfs_inode *hi = gflux_hostfs_i(d_inode(dentry));
	long ret = 0;

	mutex_lock(&hi->open_lock);
	if ((mode & FMODE_READ) && hi->read_fd < 0) {
		ret = gflux_hostfs_open_host(dentry, O_RDONLY);
		if (ret < 0)
			goto out;
		hi->read_fd = ret;
	}
	if ((mode & FMODE_WRITE) && hi->write_fd < 0) {
		ret = gflux_hostfs_open_host(dentry, O_WRONLY);
		if (ret < 0)
			goto out;
		hi->write_fd = ret;
	}
	ret = 0;
out:
	mutex_unlock(&hi->open_lock);
	return ret;
}

/*
 * Finish a guest open with host descriptor @fd (opened here unless
 * atomic_open created the file). On an export the host may change, an open
 * after the attribute lifetime revalidates attributes and drops changed
 * cached pages: close-to-open consistency.
 */
static int gflux_hostfs_open(struct inode *inode, struct file *file)
{
	struct dentry *dentry = file->f_path.dentry;
	long fd = gflux_hostfs_file_fd(file);
	int ret;

	if (fd < 0) {
		fd = gflux_hostfs_open_host(dentry, file->f_flags &
					    ~(O_CREAT | O_EXCL | O_TRUNC | O_NOCTTY));
		if (fd < 0)
			return fd;
	}
	if (S_ISREG(inode->i_mode)) {
		if (!gflux_hostfs_attr_valid(inode)) {
			struct statx stx;

			if (!gflux_hostfs_statx(fd, "", AT_EMPTY_PATH, &stx)) {
				gflux_hostfs_set_attr(inode, &stx);
			}
		}
		ret = gflux_hostfs_cache_fd(dentry, file->f_mode);
		if (ret) {
			host_syscall(__NR_close, fd);
			return ret;
		}
	}
	gflux_hostfs_set_file_fd(file, fd);
	if (file->f_mode & FMODE_READ)
		file->f_mode |= FMODE_CAN_READ;
	if (file->f_mode & FMODE_WRITE)
		file->f_mode |= FMODE_CAN_WRITE;
	if (file->f_flags & O_DIRECT)
		file->f_mode |= FMODE_CAN_ODIRECT;
	return 0;
}

static int gflux_hostfs_release(struct inode *inode, struct file *file)
{
	host_syscall(__NR_close, gflux_hostfs_file_fd(file));
	return 0;
}

static bool gflux_hostfs_iter_direct_io_aligned(const struct iov_iter *iter,
					       size_t len, loff_t pos)
{
	return !(iov_iter_alignment(iter) & (GFLUX_HOSTFS_DIRECT_IO_ALIGN - 1)) &&
	       !(len & (GFLUX_HOSTFS_DIRECT_IO_ALIGN - 1)) &&
	       !(pos & (GFLUX_HOSTFS_DIRECT_IO_ALIGN - 1));
}

static int gflux_hostfs_read_folio(struct file *file, struct folio *folio)
{
	struct gflux_hostfs_inode *hi = gflux_hostfs_i(folio->mapping->host);
	void *buf = kmap_local_folio(folio, 0);
	size_t size = folio_size(folio), done = 0;
	loff_t pos = folio_pos(folio);
	long ret = 0;

	while (done < size) {
		ret = host_syscall(__NR_pread64, hi->read_fd,
				   buf + done, size - done, pos + done);
		if (ret <= 0)
			break;
		done += ret;
	}
	if (ret >= 0) {
		memset(buf + done, 0, size - done);
		ret = 0;
	}
	flush_dcache_folio(folio);
	kunmap_local(buf);
	folio_end_read(folio, ret == 0);
	return ret;
}

static int gflux_hostfs_writepages(struct address_space *mapping,
				  struct writeback_control *wbc)
{
	struct inode *inode = mapping->host;
	struct folio *folio = NULL;
	int error = 0;

	while ((folio = writeback_iter(mapping, wbc, folio, &error))) {
		loff_t pos = folio_pos(folio);
		loff_t size = i_size_read(inode);
		size_t len = size > pos ? min_t(loff_t, folio_size(folio), size - pos) : 0;
		size_t done = 0;
		void *buf = kmap_local_folio(folio, 0);
		long ret = 0;

		folio_start_writeback(folio);
		while (done < len) {
			ret = host_syscall(__NR_pwrite64, gflux_hostfs_i(inode)->write_fd,
					   buf + done, len - done, pos + done);
			if (ret <= 0) {
				error = ret ?: -EIO;
				mapping_set_error(mapping, error);
				folio_redirty_for_writepage(wbc, folio);
				break;
			}
			done += ret;
		}
		kunmap_local(buf);
		folio_end_writeback(folio);
		folio_unlock(folio);
	}
	WRITE_ONCE(gflux_hostfs_i(inode)->attr_stale, true);
	return error;
}

static int gflux_hostfs_write_begin(const struct kiocb *iocb,
		struct address_space *mapping, loff_t pos, unsigned len,
		struct folio **foliop, void **fsdata)
{
	struct folio *folio;

	folio = __filemap_get_folio(mapping, pos >> PAGE_SHIFT,
				   FGP_WRITEBEGIN, mapping_gfp_mask(mapping));
	if (IS_ERR(folio))
		return PTR_ERR(folio);
	*foliop = folio;
	return 0;
}

static int gflux_hostfs_write_end(const struct kiocb *iocb,
		struct address_space *mapping, loff_t pos, unsigned len,
		unsigned copied, struct folio *folio, void *fsdata)
{
	void *buf = kmap_local_folio(folio, 0);
	long ret = host_syscall(__NR_pwrite64,
		gflux_hostfs_i(mapping->host)->write_fd,
		buf + offset_in_folio(folio, pos), copied, pos);

	kunmap_local(buf);
	if (ret == folio_size(folio))
		folio_mark_uptodate(folio);
	if (ret > 0 && pos + ret > i_size_read(mapping->host))
		i_size_write(mapping->host, pos + ret);
	WRITE_ONCE(gflux_hostfs_i(mapping->host)->attr_stale, true);
	folio_unlock(folio);
	folio_put(folio);
	return ret;
}

/* Generic file I/O owns cache flush/invalidation and offset accounting. */
static ssize_t gflux_hostfs_direct_IO(struct kiocb *iocb, struct iov_iter *iter)
{
	bool write = iov_iter_rw(iter) == WRITE;
	size_t len = iov_iter_count(iter), done = 0;
	loff_t pos = iocb->ki_pos;
	long fd = gflux_hostfs_file_fd(iocb->ki_filp), err = 0;
	char *buf;

	if (!gflux_hostfs_iter_direct_io_aligned(iter, len, pos))
		return -EINVAL;
	buf = (char *)__get_free_page(GFP_KERNEL);
	if (!buf)
		return -ENOMEM;
	while (done < len) {
		size_t chunk = min_t(size_t, len - done, PAGE_SIZE);
		size_t copied;
		long ret;

		if (write) {
			copied = copy_from_iter(buf, chunk, iter);
			if (copied != chunk) {
				iov_iter_revert(iter, copied);
				err = -EFAULT;
				break;
			}
		}
		ret = host_syscall(write ? __NR_pwrite64 : __NR_pread64,
				   fd, buf, chunk, pos + done);
		if (write && ret < (long)chunk)
			iov_iter_revert(iter, chunk - max(ret, 0L));
		if (ret <= 0) {
			err = ret;
			break;
		}
		if (!write) {
			copied = copy_to_iter(buf, ret, iter);
			if (copied != ret) {
				done += copied;
				err = -EFAULT;
				break;
			}
		}
		done += ret;
		if (ret < chunk)
			break;
	}
	free_page((unsigned long)buf);
	return done ? done : err;
}

static const struct address_space_operations gflux_hostfs_aops = {
	.read_folio = gflux_hostfs_read_folio,
	.writepages = gflux_hostfs_writepages,
	.dirty_folio = filemap_dirty_folio,
	.write_begin = gflux_hostfs_write_begin,
	.write_end = gflux_hostfs_write_end,
	.direct_IO = gflux_hostfs_direct_IO,
};

static int gflux_hostfs_fsync(struct file *file, loff_t start, loff_t end,
			     int datasync)
{
	if (S_ISREG(file_inode(file)->i_mode)) {
		int ret = file_write_and_wait_range(file, start, end);

		if (ret)
			return ret;
	}
	return host_syscall(datasync ? __NR_fdatasync : __NR_fsync,
			    gflux_hostfs_file_fd(file));
}

/*
 * Allocation keeps file contents, so it leaves the page cache alone. Modes
 * that change contents or shift offsets write back dirty pages first, then
 * drop the affected cached range while page faults are held off.
 */
static long gflux_hostfs_fallocate(struct file *file, int mode, loff_t offset,
				  loff_t len)
{
	struct inode *inode = file_inode(file);
	struct address_space *mapping = inode->i_mapping;
	long fd = gflux_hostfs_file_fd(file);
	bool reshape = mode & (FALLOC_FL_PUNCH_HOLE | FALLOC_FL_ZERO_RANGE |
			       FALLOC_FL_COLLAPSE_RANGE | FALLOC_FL_INSERT_RANGE);
	loff_t end = mode & (FALLOC_FL_COLLAPSE_RANGE | FALLOC_FL_INSERT_RANGE) ?
			     LLONG_MAX : offset + len - 1;
	struct statx stx;
	long ret;

	inode_lock(inode);
	if (reshape) {
		filemap_invalidate_lock(mapping);
		ret = filemap_write_and_wait_range(mapping, offset, end);
		if (ret)
			goto out;
	}
	ret = host_syscall(__NR_fallocate, fd, mode, offset, len);
	if (ret)
		goto out;
	if (reshape)
		truncate_pagecache_range(inode, offset, end);
	ret = gflux_hostfs_statx(fd, "", AT_EMPTY_PATH, &stx);
	if (!ret) {
		gflux_hostfs_set_attr(inode, &stx);
	}
out:
	if (reshape)
		filemap_invalidate_unlock(mapping);
	inode_unlock(inode);
	return ret;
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
	pos = host_syscall(__NR_lseek, fd, ctx->pos, SEEK_SET);
	if (pos < 0)
		return pos;
	buf = kmalloc(GFLUX_HOSTFS_DIRBUF_SIZE, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;
	for (;;) {
		long nread = host_syscall(__NR_getdents64, fd, buf,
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
		ret = host_syscall(__NR_readlinkat, at.dirfd, at.name, buf,
				   PATH_MAX - 1);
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

static void gflux_hostfs_dentry_expire(struct dentry *dentry)
{
	if (gflux_hostfs_sb(dentry->d_sb)->shared)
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

static const struct dentry_operations gflux_hostfs_shared_dops = {
	.d_revalidate = gflux_hostfs_revalidate,
};

/*
 * The host process creates every host object, so a new object belongs to the
 * creating task's fsuid and fsgid, as on a local filesystem, unless the host
 * process already is that owner. Under a set-group-ID directory the host gave
 * it the directory's group.
 */
static long gflux_hostfs_chown_new(struct inode *dir, long fd, long dirfd,
				   const char *name)
{
	struct gflux_hostfs_super *sbi = gflux_hostfs_sb(dir->i_sb);
	uid_t uid = from_kuid(&init_user_ns, current_fsuid());
	gid_t gid = dir->i_mode & S_ISGID ? (gid_t)-1 :
		    from_kgid(&init_user_ns, current_fsgid());

	if (uid == sbi->host_uid && (gid == (gid_t)-1 || gid == sbi->host_gid))
		return 0;
	if (fd >= 0)
		return host_syscall(__NR_fchown, fd, uid, gid);
	return host_syscall(__NR_fchownat, dirfd, name, uid, gid,
			    AT_SYMLINK_NOFOLLOW);
}

/*
 * Finish creating @dentry in @dir: give it to the creator, load its
 * attributes from @fd when the creation opened it, else by name, and
 * instantiate it. The parent's times and link count change on the host.
 */
static int gflux_hostfs_instantiate(struct inode *dir, struct dentry *dentry,
				    long dirfd, long fd)
{
	const char *name = dentry->d_name.name;
	struct inode *inode;
	struct statx stx;
	long err;

	err = gflux_hostfs_chown_new(dir, fd, dirfd, name);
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

	dirfd = gflux_hostfs_dir_get(dentry->d_parent);
	if (dirfd < 0) {
		err = dirfd;
		goto out;
	}
	fd = host_syscall(__NR_openat, dirfd, dentry->d_name.name,
			  (flags & ~(O_TRUNC | O_NOCTTY)) | O_CREAT | O_EXCL |
				  O_NOFOLLOW | O_CLOEXEC, mode);
	if (fd < 0) {
		err = fd;
		goto put;
	}
	err = gflux_hostfs_instantiate(dir, dentry, dirfd, fd);
	if (err) {
		host_syscall(__NR_close, fd);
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
static int gflux_hostfs_make(struct inode *dir, struct dentry *dentry,
			     enum gflux_hostfs_node node, umode_t mode, dev_t dev,
			     const char *target)
{
	const char *name = dentry->d_name.name;
	long dirfd = gflux_hostfs_dir_get(dentry->d_parent);
	long err;

	if (dirfd < 0)
		return dirfd;
	switch (node) {
	case GFLUX_HOSTFS_MKNOD:
		err = host_syscall(__NR_mknodat, dirfd, name, mode,
				   new_encode_dev(dev));
		break;
	case GFLUX_HOSTFS_MKDIR:
		err = host_syscall(__NR_mkdirat, dirfd, name, mode);
		break;
	case GFLUX_HOSTFS_SYMLINK:
		err = host_syscall(__NR_symlinkat, target, dirfd, name);
		break;
	}
	if (!err)
		err = gflux_hostfs_instantiate(dir, dentry, dirfd, -1);
	gflux_hostfs_dir_put(dentry->d_parent);
	return err;
}

static int gflux_hostfs_mknod(struct mnt_idmap *idmap, struct inode *dir,
			     struct dentry *dentry, umode_t mode, dev_t dev)
{
	return gflux_hostfs_make(dir, dentry, GFLUX_HOSTFS_MKNOD, mode, dev, NULL);
}

static int gflux_hostfs_create(struct mnt_idmap *idmap, struct inode *dir,
			      struct dentry *dentry, umode_t mode, bool excl)
{
	return gflux_hostfs_make(dir, dentry, GFLUX_HOSTFS_MKNOD, mode | S_IFREG,
				 0, NULL);
}

static struct dentry *gflux_hostfs_mkdir(struct mnt_idmap *idmap,
					struct inode *dir, struct dentry *dentry,
					umode_t mode)
{
	return ERR_PTR(gflux_hostfs_make(dir, dentry, GFLUX_HOSTFS_MKDIR, mode,
					 0, NULL));
}

static int gflux_hostfs_symlink(struct mnt_idmap *idmap, struct inode *dir,
			       struct dentry *dentry, const char *target)
{
	return gflux_hostfs_make(dir, dentry, GFLUX_HOSTFS_SYMLINK, 0, 0, target);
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
		err = host_syscall(__NR_linkat, old.dirfd, old.name, dirfd,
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
	err = host_syscall(__NR_unlinkat, dirfd, dentry->d_name.name, flags);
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
		err = host_syscall(__NR_renameat2, old_fd,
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

static const struct inode_operations gflux_hostfs_file_iops = {
	.getattr = gflux_hostfs_getattr,
	.setattr = gflux_hostfs_setattr,
};

static const struct inode_operations gflux_hostfs_dir_iops = {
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
};

static const struct inode_operations gflux_hostfs_symlink_iops = {
	.get_link = gflux_hostfs_get_link,
	.getattr = gflux_hostfs_getattr,
	.setattr = gflux_hostfs_setattr,
};

static const struct file_operations gflux_hostfs_file_fops = {
	.llseek = generic_file_llseek,
	.read_iter = generic_file_read_iter,
	.write_iter = generic_file_write_iter,
	.mmap_prepare = generic_file_mmap_prepare,
	.splice_read = filemap_splice_read,
	.splice_write = iter_file_splice_write,
	.open = gflux_hostfs_open,
	.release = gflux_hostfs_release,
	.fsync = gflux_hostfs_fsync,
	.fallocate = gflux_hostfs_fallocate,
};

static const struct file_operations gflux_hostfs_dir_fops = {
	.llseek = generic_file_llseek,
	.iterate_shared = gflux_hostfs_readdir,
	.read = generic_read_dir,
	.fsync = gflux_hostfs_fsync,
	.open = gflux_hostfs_open,
	.release = gflux_hostfs_release,
};

static int gflux_hostfs_statfs(struct dentry *dentry, struct kstatfs *buf)
{
	struct statfs st;
	long err;

	err = host_syscall(__NR_fstatfs, gflux_hostfs_sb(dentry->d_sb)->fd, &st);
	if (err)
		return err;
	buf->f_type = st.f_type;
	buf->f_bsize = st.f_bsize;
	buf->f_blocks = st.f_blocks;
	buf->f_bfree = st.f_bfree;
	buf->f_bavail = st.f_bavail;
	buf->f_files = st.f_files;
	buf->f_ffree = st.f_ffree;
	buf->f_fsid = st.f_fsid;
	buf->f_namelen = st.f_namelen;
	return 0;
}

static void gflux_hostfs_evict_inode(struct inode *inode)
{
	struct gflux_hostfs_inode *hi = gflux_hostfs_i(inode);
	int dir_fd = -1;

	truncate_inode_pages_final(&inode->i_data);
	clear_inode(inode);
	spin_lock(&gflux_hostfs_dir_lock);
	dir_fd = hi->dir_fd;
	if (dir_fd >= 0) {
		list_del(&hi->dir_lru);
		gflux_hostfs_nr_dir_fds--;
	}
	spin_unlock(&gflux_hostfs_dir_lock);
	if (dir_fd >= 0)
		host_syscall(__NR_close, dir_fd);
	if (hi->read_fd >= 0)
		host_syscall(__NR_close, hi->read_fd);
	if (hi->write_fd >= 0)
		host_syscall(__NR_close, hi->write_fd);
}

static const struct super_operations gflux_hostfs_sb_ops = {
	.alloc_inode = gflux_hostfs_alloc_inode,
	.free_inode = gflux_hostfs_free_inode,
	.statfs = gflux_hostfs_statfs,
	.drop_inode = inode_just_drop,
	.evict_inode = gflux_hostfs_evict_inode,
};

static int gflux_hostfs_fill_super(struct super_block *sb, struct fs_context *fc)
{
	struct gflux_hostfs_export *export = fc->fs_private;
	struct gflux_hostfs_super *sbi;
	struct inode *inode;
	struct statx stx;
	int err;

	sbi = kzalloc(sizeof(*sbi), GFP_KERNEL);
	if (!sbi)
		return -ENOMEM;
	sbi->fd = export->fd;
	sbi->shared = export->shared;
	sbi->host_uid = host_syscall(__NR_geteuid);
	sbi->host_gid = host_syscall(__NR_getegid);
	sb->s_fs_info = sbi;
	sb->s_magic = HOSTFS_SUPER_MAGIC;
	sb->s_maxbytes = MAX_LFS_FILESIZE;
	sb->s_op = &gflux_hostfs_sb_ops;
	if (sbi->shared)
		set_default_d_op(sb, &gflux_hostfs_shared_dops);
	/* Writeback needs a real BDI: the noop BDI has no writeback capability,
	 * so dirty shared mappings would never reach the host and sync() would
	 * skip this superblock.
	 */
	err = super_setup_bdi(sb);
	if (err)
		return err;
	err = gflux_hostfs_statx(sbi->fd, "", AT_EMPTY_PATH, &stx);
	if (err)
		return err;
	inode = gflux_hostfs_iget(sb, &stx);
	if (IS_ERR(inode))
		return PTR_ERR(inode);
	sb->s_root = d_make_root(inode);
	return sb->s_root ? 0 : -ENOMEM;
}

static struct gflux_hostfs_export *gflux_hostfs_find(const char *tag)
{
	for (unsigned int i = 0; i < gflux_hostfs_nr_exports; i++)
		if (!strcmp(gflux_hostfs_exports[i].tag, tag))
			return &gflux_hostfs_exports[i];
	return NULL;
}

enum { Opt_fd, Opt_shared };

static const struct fs_parameter_spec gflux_hostfs_params[] = {
	fsparam_u32("fd", Opt_fd),
	fsparam_flag("shared", Opt_shared),
	{}
};

/*
 * "fd" registers the context's source tag for an inherited host descriptor;
 * "shared" marks an export the host may change. Both are bootstrap-only.
 */
static int gflux_hostfs_parse_param(struct fs_context *fc,
				    struct fs_parameter *param)
{
	struct gflux_hostfs_export *export;
	struct fs_parse_result result;
	int opt, err = 0;

	/* The VFS normally consumes "source" before this callback.  Kernels
	 * using the fsconfig compatibility path may pass it through instead.
	 * Keep source-only mounts usable after bootstrap sealing. */
	if (READ_ONCE(gflux_hostfs_sealed) && !strcmp(param->key, "source")) {
		if (!fc->source) {
			fc->source = kstrdup(param->string, GFP_KERNEL);
			if (!fc->source)
				return -ENOMEM;
		}
		return 0;
	}
	opt = fs_parse(fc, gflux_hostfs_params, param, &result);
	if (opt < 0)
		return opt;
	if (!fc->source || strlen(fc->source) >= GFLUX_HOSTFS_TAG_MAX)
		return invalf(fc, "gflux_hostfs: export needs a tag");
	mutex_lock(&gflux_hostfs_exports_lock);
	export = gflux_hostfs_find(fc->source);
	if (opt == Opt_shared) {
		if (READ_ONCE(gflux_hostfs_sealed))
			err = -EPERM;
		else if (export)
			export->shared = true;
		else
			err = -ENOENT;
	} else if (opt == Opt_fd) {
		if (READ_ONCE(gflux_hostfs_sealed))
			err = -EPERM;
		else if (export)
			err = -EEXIST;
		else if (gflux_hostfs_nr_exports == GFLUX_HOSTFS_MAX_EXPORTS)
			err = -ENOSPC;
		else {
			export = &gflux_hostfs_exports[gflux_hostfs_nr_exports++];
			strscpy(export->tag, fc->source);
			export->fd = result.uint_32;
		}
	} else {
		err = export ? 0 : -ENOENT;
	}
	mutex_unlock(&gflux_hostfs_exports_lock);
	return err;
}

static int gflux_hostfs_get_tree(struct fs_context *fc)
{
	struct gflux_hostfs_export *export;
	int err;

	mutex_lock(&gflux_hostfs_exports_lock);
	export = fc->source ? gflux_hostfs_find(fc->source) : NULL;
	err = !export ? -ENOENT : export->mounted ? -EBUSY : 0;
	if (!err)
		export->mounted = true;
	mutex_unlock(&gflux_hostfs_exports_lock);
	if (err)
		return err;
	fc->fs_private = export;
	err = get_tree_nodev(fc, gflux_hostfs_fill_super);
	if (err) {
		mutex_lock(&gflux_hostfs_exports_lock);
		export->mounted = false;
		mutex_unlock(&gflux_hostfs_exports_lock);
	}
	return err;
}

static const struct fs_context_operations gflux_hostfs_context_ops = {
	.parse_param = gflux_hostfs_parse_param,
	.get_tree = gflux_hostfs_get_tree,
};

static int gflux_hostfs_init_context(struct fs_context *fc)
{
	fc->ops = &gflux_hostfs_context_ops;
	return 0;
}

static void gflux_hostfs_kill_sb(struct super_block *sb)
{
	struct gflux_hostfs_super *sbi = sb->s_fs_info;

	kill_anon_super(sb);
	kfree(sbi);
}

static struct file_system_type gflux_hostfs_type = {
	.owner = THIS_MODULE,
	.name = GFLUX_HOSTFS_NAME,
	.init_fs_context = gflux_hostfs_init_context,
	.kill_sb = gflux_hostfs_kill_sb,
};

static int __init gflux_hostfs_init(void)
{
	return register_filesystem(&gflux_hostfs_type);
}
fs_initcall(gflux_hostfs_init);
