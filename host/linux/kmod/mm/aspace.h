/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _GFLUX_ASPACE_H
#define _GFLUX_ASPACE_H

#include <linux/kref.h>
#include <linux/spinlock.h>
#include <linux/xarray.h>
#include <gflux/linux/switcher.h>
#include "shadow.h"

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

int gflux_aspace_create(struct gflux_mm_ctx *ctx);
int gflux_aspace_destroy(struct gflux_mm_ctx *ctx, unsigned long id);
void gflux_aspace_destroy_all(struct gflux_mm_ctx *ctx);
struct gflux_aspace *gflux_aspace_get(struct gflux_mm_ctx *ctx, u32 id);
void gflux_aspace_put(struct gflux_aspace *aspace);
int gflux_aspace_notifier_register(struct gflux_mm_ctx *ctx);
int gflux_register_ram(struct gflux_mm_ctx *ctx, unsigned long size);
int gflux_pte_publish(struct gflux_mm_ctx *ctx, unsigned long arg);
void gflux_pte_publish_run(struct gflux_mm_ctx *ctx, struct gflux_aspace *aspace,
			   struct gflux_shadow_reserve *reserve,
			   struct gflux_run_publish *shared, u32 count);
int gflux_pte_revoke(struct gflux_mm_ctx *ctx, unsigned long arg);

#endif
