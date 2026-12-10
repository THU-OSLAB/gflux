// SPDX-License-Identifier: GPL-2.0
/*
 * Internal interface of gflux_hostfs, shared by its superblock, inode,
 * directory and file operations.
 */
#ifndef _GFLUX_HOSTFS_H
#define _GFLUX_HOSTFS_H

#include <linux/dcache.h>
#include <linux/fs.h>
#include <linux/jiffies.h>
#include <linux/limits.h>
#include <linux/list.h>
#include <linux/mutex.h>
#include <linux/spinlock.h>
#include <linux/stat.h>
#include <linux/types.h>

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
 * @shared: the host or another sandbox may change the export, so dentries
 * and attributes expire after GFLUX_HOSTFS_TTL; otherwise this guest is the
 * only writer and its caches are authoritative.
 */
struct gflux_hostfs_super {
	int fd;
	bool shared;
	uid_t host_uid;
	gid_t host_gid;
	/* Directory descriptors cached for this mount, least recently used first. */
	spinlock_t dir_lock;
	struct list_head dir_lru;
	unsigned int nr_dir_fds;
};

static inline struct gflux_hostfs_super *gflux_hostfs_sb(struct super_block *sb)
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

static inline struct gflux_hostfs_inode *gflux_hostfs_i(struct inode *inode)
{
	return container_of(inode, struct gflux_hostfs_inode, inode);
}

/* A file's host descriptor is stored offset by one so that zero means none. */
static inline long gflux_hostfs_file_fd(struct file *file)
{
	return (long)file->private_data - 1;
}

static inline void gflux_hostfs_set_file_fd(struct file *file, long fd)
{
	file->private_data = (void *)(fd + 1);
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

/* Directory LRU state, owned by dir.c; evict_inode detaches under the lock. */

extern const struct address_space_operations gflux_hostfs_aops;
extern const struct inode_operations gflux_hostfs_dir_iops;
extern const struct file_operations gflux_hostfs_file_fops;
extern const struct file_operations gflux_hostfs_dir_fops;
extern const struct dentry_operations gflux_hostfs_shared_dops;

struct inode *gflux_hostfs_iget(struct super_block *sb,
				const struct statx *stx);
int gflux_hostfs_inode_test(struct inode *inode, void *data);
int gflux_hostfs_statx(int dirfd, const char *name, int flags,
		       struct statx *stx);
void gflux_hostfs_set_attr(struct inode *inode, const struct statx *stx);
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
