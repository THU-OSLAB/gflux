/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _GFLUX_ASPACE_H
#define _GFLUX_ASPACE_H

#include <linux/kref.h>
#include <linux/spinlock.h>
#include <linux/xarray.h>
#include <gflux/linux/switcher.h>
#include "pgtable.h"

struct gflux_mm_ctx;

struct gflux_aspace {
	pgd_t *root;
	u32 key;
	struct kref refs;
	/* Shadow PTEs, their metadata, rmap, watermark and the flags below. */
	spinlock_t lock;
	/* Guest RAM page number to the first slot of its reverse map chain. */
	struct xarray rmap;
	u64 watermark;
	/* Callers that cleared leaves and have not flushed yet. */
	unsigned int pending_flushes;
	/* No publication succeeds any more. */
	bool sealed;
	bool destroyed;
};

struct gflux_aspace *gflux_aspace_alloc(void);
int gflux_aspace_create(struct gflux_mm_ctx *ctx);
int gflux_aspace_destroy(struct gflux_mm_ctx *ctx, unsigned long id);
void gflux_aspace_destroy_all(struct gflux_mm_ctx *ctx);
struct gflux_aspace *gflux_aspace_get(struct gflux_mm_ctx *ctx, u32 id);
void gflux_aspace_put(struct gflux_aspace *aspace);
u64 gflux_invalidate_snapshot(struct gflux_mm_ctx *ctx);
bool gflux_invalidate_retry(struct gflux_mm_ctx *ctx, u64 seq);
int gflux_aspace_notifier_register(struct gflux_mm_ctx *ctx);
int gflux_register_ram(struct gflux_mm_ctx *ctx, unsigned long size);
int gflux_pte_batch(struct gflux_mm_ctx *ctx, unsigned long arg);
#ifdef CONFIG_GFLUX_PKS
struct gflux_root;
long gflux_pte_revoke_local(struct gflux_mm_ctx *ctx, struct gflux_root *root,
			    unsigned long va, unsigned long nr, u64 epoch);
#endif
void gflux_pte_publish_run(struct gflux_mm_ctx *ctx, struct gflux_aspace *aspace,
			   struct gflux_shadow_reserve *reserve,
			   struct gflux_run_publish *shared, u32 count);

#endif
