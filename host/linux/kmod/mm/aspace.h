/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _GFLUX_ASPACE_H
#define _GFLUX_ASPACE_H

#include <linux/kref.h>
#include <linux/pgtable.h>
#include <gflux/linux/switcher.h>
#include <linux/rbtree.h>
#include <linux/spinlock.h>

struct gflux_mm_ctx;
struct gflux_aspace_leaf;

/* A short run can straddle two PMDs, each needing up to four new tables. */
struct gflux_shadow_reserve {
	void *pages[8];
	unsigned int nr;
};

/* Only the running host thread takes from or refills its reserve. */
struct gflux_publish_reserve {
	struct gflux_shadow_reserve shadow;
	struct gflux_aspace_leaf *leaves[GFLUX_RUN_PUBLISH_MAX_PAGES];
	unsigned int nr;
};

struct gflux_aspace {
	pgd_t *root;
	u32 key;
	struct kref refs;
	/* Only the watermark, leaf tree and hardware PTEs are changed here. */
	spinlock_t lock;
	struct rb_root leaves;
	u64 watermark;
	unsigned int retirements;
	bool sealed;
};

int gflux_aspace_create(struct gflux_mm_ctx *ctx);
int gflux_aspace_destroy(struct gflux_mm_ctx *ctx, unsigned long id);
struct gflux_aspace *gflux_aspace_get(struct gflux_mm_ctx *ctx, u32 id);
void gflux_aspace_put(struct gflux_aspace *aspace);
int gflux_register_ram(struct gflux_mm_ctx *ctx, unsigned long size);
int gflux_pte_publish(struct gflux_mm_ctx *ctx, unsigned long arg);
void gflux_publish_reserve_fill(struct gflux_publish_reserve *reserve);
void gflux_publish_reserve_free(struct gflux_publish_reserve *reserve);
void gflux_pte_publish_run(struct gflux_mm_ctx *ctx, struct gflux_aspace *aspace,
			   struct gflux_publish_reserve *reserve,
			   struct gflux_run_publish *shared, u32 count);
int gflux_pte_revoke(struct gflux_mm_ctx *ctx, unsigned long arg);

#endif
