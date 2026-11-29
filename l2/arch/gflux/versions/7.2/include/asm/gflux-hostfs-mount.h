/* SPDX-License-Identifier: GPL-2.0 */
#include <linux/fs_context.h>

static int flux_hostfs_fill_tree(struct super_block *sb, struct fs_context *fc)
{
	return flux_hostfs_fill_super(sb, fc->source, fc->sb_flags & SB_SILENT);
}

static int flux_hostfs_get_tree(struct fs_context *fc)
{
	return get_tree_nodev(fc, flux_hostfs_fill_tree);
}

static const struct fs_context_operations flux_hostfs_context_ops = {
	.get_tree = flux_hostfs_get_tree,
};

static int flux_hostfs_init_context(struct fs_context *fc)
{
	fc->ops = &flux_hostfs_context_ops;
	return 0;
}

#define GFLUX_HOSTFS_MOUNT .init_fs_context = flux_hostfs_init_context,
