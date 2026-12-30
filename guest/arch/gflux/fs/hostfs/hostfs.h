// SPDX-License-Identifier: GPL-2.0
/*
 * Internal interface of gflux_hostfs, shared by its superblock, inode,
 * directory, file and xattr operations.
 */
#ifndef _GFLUX_HOSTFS_H
#define _GFLUX_HOSTFS_H

#include <linux/atomic.h>
#include <linux/bits.h>
#include <linux/cache.h>
#include <linux/dcache.h>
#include <linux/fs.h>
#include <linux/jiffies.h>
#include <linux/limits.h>
#include <linux/list.h>
#include <linux/mutex.h>
#include <linux/spinlock.h>
#include <linux/stat.h>
#include <linux/types.h>

struct xattr_handler;

#define GFLUX_HOSTFS_NAME "gflux_hostfs"
#define GFLUX_HOSTFS_DIRBUF_SIZE 4096
/* Pages/folios batched into one host preadv or pwritev2 call. */
#define GFLUX_HOSTFS_IO_PAGES 32
#define GFLUX_HOSTFS_MAX_EXPORTS 80
#define GFLUX_HOSTFS_TAG_MAX 64
/* Directory descriptors retained for unused directories across all mounts. */
#define GFLUX_HOSTFS_DIR_FDS 1024
/* Attribute and dentry lifetime on exports the host may change. */
#define GFLUX_HOSTFS_TTL HZ
#define GFLUX_HOSTFS_STATX (STATX_BASIC_STATS | STATX_MNT_ID)
/* An attribute lifetime that never elapses, for exports that cannot change. */
#define GFLUX_HOSTFS_ATTR_FOREVER ULONG_MAX

/*
 * Export cache policy, selected once at mount time in fill_super():
 * - EXCLUSIVE: only this guest writes the export; names are permanent and
 *   attributes refresh from the host only after a local mutation.
 * - IMMUTABLE: read-only export promised unchanged by the host; names and
 *   attributes never expire.
 * - MUTABLE: host may modify the export concurrently; names and attributes
 *   expire after GFLUX_HOSTFS_TTL.
 */
enum gflux_hostfs_cache {
	GFLUX_HOSTFS_CACHE_EXCLUSIVE,
	GFLUX_HOSTFS_CACHE_IMMUTABLE,
	GFLUX_HOSTFS_CACHE_MUTABLE,
};

/*
 * Per-inode xattr presence cache for EXCLUSIVE and IMMUTABLE exports (always
 * GFLUX_XATTR_UNKNOWN on MUTABLE exports).  Writers hold hi->xattr_lock;
 * lockless readers use READ_ONCE().
 */
enum gflux_hostfs_xattr_state {
	GFLUX_XATTR_UNKNOWN = 0,
	GFLUX_XATTR_EMPTY,
	GFLUX_XATTR_NONEMPTY,
};

/*
 * Per-mount superblock state (sb->s_fs_info).
 *
 * Read-mostly mount metadata is initialized once in fill_super() and grouped
 * ahead of the cacheline-aligned mutable @xattr_unsupported bitmask to prevent
 * false sharing on hot lookup and getattr paths.
 */
struct gflux_hostfs_super {
	/* Read-mostly: immutable after fill_super(). */
	int fd;
	enum gflux_hostfs_cache cache;
	uid_t host_uid;
	gid_t host_gid;
	u64 memory_mount;

	/*
	 * Mutable: bitmask of enum gflux_hostfs_xattr_class values rejected
	 * with EOPNOTSUPP on this mount; updated locklessly via atomic ops.
	 */
	atomic_t xattr_unsupported ____cacheline_aligned_in_smp;
};

static inline struct gflux_hostfs_super *gflux_hostfs_sb(struct super_block *sb)
{
	return sb->s_fs_info;
}

/*
 * Per-inode state.
 *
 * A directory holds an O_PATH descriptor while in use or among the
 * GFLUX_HOSTFS_DIR_FDS most recently used; non-directories hold none and are
 * addressed via their parent.  read(2)/write(2) use the open file's host fd.
 * Memory-mapped regular files keep backing descriptors (@read_fd, @write_fd)
 * for fault reads and shared-mapping writeback, outliving application opens.
 *
 * Lock ordering:
 *   inode_lock -> filemap_invalidate_lock -> open_lock / xattr_lock
 *   -> inode->i_lock (leaf) / global dir_cache.lock (leaf)
 * Never perform host calls while holding inode->i_lock or dir_cache.lock.
 */
struct gflux_hostfs_inode {
	struct inode inode;

	/* Read-mostly: @mnt_id set once at iget; @link published once via cmpxchg. */
	u64 mnt_id;
	const char *link;

	/* Attribute cache: written under inode->i_lock; read locklessly via READ_ONCE(). */
	unsigned long attr_expire;
	u64 attr_seq;
	bool attr_stale;

	/* Directory O_PATH LRU state: owned by dir.c under dir_cache.lock. */
	int dir_fd;
	unsigned int dir_users;
	struct list_head dir_lru;

	/* Backing descriptors for mmap I/O: written under @open_lock; read via READ_ONCE(). */
	struct mutex open_lock;
	int read_fd;
	int write_fd;

	/* Xattr serialization and presence state (enum gflux_hostfs_xattr_state). */
	struct mutex xattr_lock;
	u8 xattr_state;
};

static inline struct gflux_hostfs_inode *gflux_hostfs_i(struct inode *inode)
{
	return container_of(inode, struct gflux_hostfs_inode, inode);
}

/*
 * A file's host descriptor is stored in file->private_data offset by one so
 * that NULL means "no descriptor".  The top bit marks a freshly opened
 * directory descriptor still at host offset 0, letting readdir() skip a
 * redundant lseek(fd, 0, SEEK_SET) on the initial getdents64().
 */
#define GFLUX_HOSTFS_FD_DIR_FRESH	(1UL << (BITS_PER_LONG - 1))

static inline long gflux_hostfs_file_fd(struct file *file)
{
	unsigned long val = (unsigned long)READ_ONCE(file->private_data) &
			    ~GFLUX_HOSTFS_FD_DIR_FRESH;

	return (long)val - 1;
}

static inline void gflux_hostfs_set_file_fd(struct file *file, long fd)
{
	WRITE_ONCE(file->private_data,
		   fd < 0 ? NULL : (void *)(unsigned long)(fd + 1));
}

static inline void gflux_hostfs_set_dir_fresh(struct file *file, long fd)
{
	WRITE_ONCE(file->private_data,
		   (void *)((unsigned long)(fd + 1) | GFLUX_HOSTFS_FD_DIR_FRESH));
}

static inline bool gflux_hostfs_clear_dir_fresh(struct file *file)
{
	unsigned long val = (unsigned long)READ_ONCE(file->private_data);

	if (!(val & GFLUX_HOSTFS_FD_DIR_FRESH))
		return false;
	WRITE_ONCE(file->private_data,
		   (void *)(val & ~GFLUX_HOSTFS_FD_DIR_FRESH));
	return true;
}

static inline u64 gflux_hostfs_attr_seq(struct inode *inode)
{
	return READ_ONCE(gflux_hostfs_i(inode)->attr_seq);
}

static inline long gflux_hostfs_inode_fd(struct gflux_hostfs_inode *hi)
{
	long fd = READ_ONCE(hi->read_fd);

	return fd >= 0 ? fd : READ_ONCE(hi->write_fd);
}

/*
 * Borrowed host address of a dentry: either its parent's held directory fd and
 * snapshotted component name, or the export root fd with AT_EMPTY_PATH.
 * Every successful gflux_hostfs_at_get() must be paired with gflux_hostfs_at_put().
 */
struct gflux_hostfs_at {
	struct dentry *parent;
	struct name_snapshot snapshot;
	const char *name;
	long dirfd;
	int empty;
};

extern const struct address_space_operations gflux_hostfs_aops;
extern const struct inode_operations gflux_hostfs_dir_iops;
extern const struct file_operations gflux_hostfs_file_fops;
extern const struct file_operations gflux_hostfs_dir_fops;
extern const struct dentry_operations gflux_hostfs_mutable_dops;

extern const struct xattr_handler * const gflux_hostfs_xattr_handlers[];
ssize_t gflux_hostfs_listxattr(struct dentry *dentry, char *list, size_t size);
int gflux_hostfs_prepare_mode(struct inode *dir, umode_t *mode);
struct posix_acl *gflux_hostfs_get_inode_acl(struct inode *inode, int type,
					     bool rcu);
int gflux_hostfs_set_acl(struct mnt_idmap *idmap, struct dentry *dentry,
			 struct posix_acl *acl, int type);

struct inode *gflux_hostfs_iget(struct super_block *sb,
				const struct statx *stx);
int gflux_hostfs_inode_test(struct inode *inode, void *data);
int gflux_hostfs_statx(int dirfd, const char *name, int flags,
		       struct statx *stx);
void gflux_hostfs_set_attr(struct inode *inode, const struct statx *stx);
void gflux_hostfs_set_attr_seq(struct inode *inode, const struct statx *stx,
			       u64 seq);
void gflux_hostfs_attr_invalidate(struct inode *inode);
bool gflux_hostfs_attr_valid(struct inode *inode);
int gflux_hostfs_getattr(struct mnt_idmap *idmap, const struct path *path,
			 struct kstat *stat, u32 request_mask,
			 unsigned int flags);
int gflux_hostfs_setattr(struct mnt_idmap *idmap, struct dentry *dentry,
			 struct iattr *attr);

long gflux_hostfs_dir_get(struct dentry *dentry);
void gflux_hostfs_dir_put(struct dentry *dentry);
void gflux_hostfs_dir_evict(struct inode *inode);
int gflux_hostfs_at_get(struct dentry *dentry, struct gflux_hostfs_at *at);
void gflux_hostfs_at_put(struct gflux_hostfs_at *at);

long gflux_hostfs_open_host(struct dentry *dentry, int flags);
int gflux_hostfs_open(struct inode *inode, struct file *file);
int gflux_hostfs_release(struct inode *inode, struct file *file);
int gflux_hostfs_fsync(struct file *file, loff_t start, loff_t end,
		       int datasync);

#endif /* _GFLUX_HOSTFS_H */
