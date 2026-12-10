/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _GFLUX_KMOD_HOST_EVENT_H
#define _GFLUX_KMOD_HOST_EVENT_H

#include <linux/list.h>
#include <linux/mutex.h>

struct gflux_mm_ctx;

/* Host descriptor event bindings; entries are private to event.c. */
#define GFLUX_HOST_EVENTS_MAX 64

struct gflux_host_event_table {
	struct list_head list;
	struct mutex lock;
	unsigned int count;
};

int gflux_host_event_bind(struct gflux_mm_ctx *ctx, unsigned long arg);
int gflux_host_event_unbind(struct gflux_mm_ctx *ctx, unsigned long arg);
void gflux_host_event_destroy(struct gflux_mm_ctx *ctx);

#endif /* _GFLUX_KMOD_HOST_EVENT_H */
