/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _GFLUX_KMOD_HOST_EVENT_H
#define _GFLUX_KMOD_HOST_EVENT_H

#include <linux/cache.h>
#include <linux/list.h>
#include <linux/mutex.h>
#include <linux/spinlock.h>
#include <linux/xarray.h>

struct gflux_mm_ctx;

/* Maximum dedicated-vector host event bindings per guest instance. */
#define GFLUX_HOST_EVENTS_MAX 64

/*
 * Per-context host descriptor readiness table.
 *
 * Lock ordering: `lock` (mutex) -> wait-queue locks (inside vfs_poll /
 * remove_wait_queue) -> `ready_lock` (IRQ-safe spinlock). Never acquire
 * `lock` under `ready_lock` or a wait-queue lock.
 *
 * `bindings` is mutated under `lock` and read locklessly under RCU in
 * gflux_host_event_arm(). `ready_lock` and `ready` live on a separate cache
 * line from the registry to prevent false sharing between wake callbacks and
 * bind/unbind/arm lookups.
 */
struct gflux_host_event_table {
	/* Binding registry and configuration; mutated only under `lock`. */
	struct mutex lock;
	struct xarray bindings;
	unsigned int dedicated;
	unsigned int queued;
	unsigned int cpu, vector;

	/* Hot readiness queue; mutated in atomic wake callbacks, arm, and take. */
	spinlock_t ready_lock ____cacheline_aligned_in_smp;
	struct list_head ready;
};

void gflux_host_events_init(struct gflux_mm_ctx *ctx);
int gflux_host_event_bind(struct gflux_mm_ctx *ctx, unsigned long arg);
int gflux_host_event_unbind(struct gflux_mm_ctx *ctx, unsigned long arg);
int gflux_host_event_arm(struct gflux_mm_ctx *ctx, unsigned long arg);
int gflux_host_event_take(struct gflux_mm_ctx *ctx, unsigned long arg);
void gflux_host_event_destroy(struct gflux_mm_ctx *ctx);

#endif /* _GFLUX_KMOD_HOST_EVENT_H */
