/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _GFLUX_ASPACE_H
#define _GFLUX_ASPACE_H

#include <linux/kref.h>
#include <linux/rbtree.h>
#include <linux/spinlock.h>

struct gflux_mm_ctx;
struct mm_struct;

struct gflux_aspace {
	struct mm_struct *root;
	struct kref refs;
	/* Only the watermark, leaf tree and hardware PTEs are changed here. */
	spinlock_t lock;
	struct rb_root leaves;
	u64 watermark;
	unsigned int retirements;
	bool sealed;
};

struct gflux_aspace *gflux_aspace_alloc(void);
void gflux_aspace_put(struct gflux_aspace *aspace);
int gflux_register_ram(struct gflux_mm_ctx *ctx, unsigned long size);
int gflux_pte_publish(struct gflux_mm_ctx *ctx, unsigned long arg);
int gflux_pte_revoke(struct gflux_mm_ctx *ctx, unsigned long arg);

#endif
