/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _GFLUX_ASPACE_H
#define _GFLUX_ASPACE_H

#include "mm.h"

int gflux_aspace_create(struct gflux_mm_ctx *ctx, unsigned long parent);
int gflux_aspace_destroy(struct gflux_mm_ctx *ctx, unsigned long key);
void gflux_aspace_destroy_all(struct gflux_mm_ctx *ctx);
void gflux_aspace_put(struct gflux_aspace *aspace);

/* The index holds a reference until erase. RCU protects the counter
 * across a concurrent last put. Only a successful get pins the contents
 * (the Linux mm or the shadow tables), which can be released immediately.
 */
static inline struct gflux_aspace *gflux_aspace_get(struct gflux_mm_ctx *ctx, u32 key)
{
	struct gflux_aspace *aspace;

	rcu_read_lock();
	aspace = xa_load(&ctx->aspaces, key);
	if (aspace && !kref_get_unless_zero(&aspace->refs))
		aspace = NULL;
	rcu_read_unlock();
	return aspace;
}

#endif
