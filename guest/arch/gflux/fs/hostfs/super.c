// SPDX-License-Identifier: GPL-2.0
/*
 * gflux_hostfs: host files for a guest kernel that runs inside the host
 * process. Every host call is a single-component *at() system call relative
 * to a held directory descriptor: the guest resolves names and symbolic links
 * itself, and the host never walks a path outside an export.
 */
#include <asm/host_call.h>
#include <asm/hostfs.h>
#include <linux/dcache.h>
#include <linux/fcntl.h>
#include <linux/fs.h>
#include <linux/fs_context.h>
#include <linux/fs_parser.h>
#include <linux/init.h>
#include <linux/magic.h>
#include <linux/module.h>
#include <linux/slab.h>
#include <linux/stat.h>
#include <linux/statfs.h>
#include <linux/magic.h>
#include <linux/string.h>
#include "hostfs.h"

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

static struct inode *gflux_hostfs_alloc_inode(struct super_block *sb)
{
	struct gflux_hostfs_inode *hi = kzalloc(sizeof(*hi), GFP_KERNEL);

	if (!hi)
		return NULL;
	inode_init_once(&hi->inode);
	mutex_init(&hi->open_lock);
	mutex_init(&hi->xattr_lock);
	INIT_LIST_HEAD(&hi->dir_lru);
	hi->dir_fd = hi->read_fd = hi->write_fd = -1;
	return &hi->inode;
}

static void gflux_hostfs_free_inode(struct inode *inode)
{
	kfree(gflux_hostfs_i(inode)->link);
	kfree(gflux_hostfs_i(inode));
}

static int gflux_hostfs_statfs(struct dentry *dentry, struct kstatfs *buf)
{
	struct statfs st;
	long err;

	err = host_fstatfs(gflux_hostfs_sb(dentry->d_sb)->fd, &st);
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

	truncate_inode_pages_final(&inode->i_data);
	clear_inode(inode);
	gflux_hostfs_dir_evict(inode);
	if (hi->read_fd >= 0)
		host_close(hi->read_fd);
	if (hi->write_fd >= 0)
		host_close(hi->write_fd);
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
	struct statfs fs;
	struct inode *inode;
	struct statx stx;
	int err;

	sbi = kzalloc(sizeof(*sbi), GFP_KERNEL);
	if (!sbi)
		return -ENOMEM;
	sbi->fd = export->fd;
	/*
	 * The existing "shared" option selects mutable caching.  A read-only
	 * export of the tree is immutable: this guest cannot write it and the
	 * export contract promises the host leaves it unchanged.  Any other
	 * export is changed only by this guest.
	 */
	if (export->shared)
		sbi->cache = GFLUX_HOSTFS_CACHE_MUTABLE;
	else if (sb_rdonly(sb))
		sbi->cache = GFLUX_HOSTFS_CACHE_IMMUTABLE;
	else
		sbi->cache = GFLUX_HOSTFS_CACHE_EXCLUSIVE;
	spin_lock_init(&sbi->dir_lock);
	INIT_LIST_HEAD(&sbi->dir_lru);
	sbi->host_uid = host_geteuid();
	sbi->host_gid = host_getegid();
	sb->s_fs_info = sbi;
	sb->s_magic = HOSTFS_SUPER_MAGIC;
	sb->s_blocksize = PAGE_SIZE;
	sb->s_blocksize_bits = PAGE_SHIFT;
	sb->s_maxbytes = MAX_LFS_FILESIZE;
	sb->s_op = &gflux_hostfs_sb_ops;
	sb->s_xattr = gflux_hostfs_xattr_handlers;
#ifdef CONFIG_FS_POSIX_ACL
	sb->s_flags |= SB_POSIXACL;
#endif
	if (sbi->cache == GFLUX_HOSTFS_CACHE_MUTABLE)
		set_default_d_op(sb, &gflux_hostfs_mutable_dops);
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
	/* RAM exports have no filesystem device queue. Do not extend this
	 * policy to a nested mount supplied by a recursive bind.
	 */
	if ((stx.stx_mask & STATX_MNT_ID) && !host_fstatfs(sbi->fd, &fs) &&
	    (fs.f_type == RAMFS_MAGIC || fs.f_type == TMPFS_MAGIC))
		sbi->memory_mount = stx.stx_mnt_id;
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
 * "shared" selects mutable caching for an export the host may change.  A
 * read-only mount selects immutable caching among the rest.  Both are
 * bootstrap-only.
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
	.fs_flags = FS_ALLOW_IDMAP,
	.init_fs_context = gflux_hostfs_init_context,
	.kill_sb = gflux_hostfs_kill_sb,
};

static int __init gflux_hostfs_init(void)
{
	return register_filesystem(&gflux_hostfs_type);
}
fs_initcall(gflux_hostfs_init);
