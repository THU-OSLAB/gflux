/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _GFLUX_DETACH_MM_H
#define _GFLUX_DETACH_MM_H

#include <linux/kref.h>
#include <linux/mm_types.h>
#include <linux/preempt.h>
#include <linux/xarray.h>
#include <gflux/linux/detach.h>
#include "event.h"

struct gflux_mm_ctx {
	struct mm_struct *control_mm;
	struct xarray aspaces;
	struct xarray vcpus;
	struct gflux_host_event_table host_events;
	u32 next_aspace_id;
	/* Registration publishes a stable reference to the RAM backing. */
	struct file *ram;
	unsigned long bytes;
};

struct gflux_aspace {
	struct kref refs;
	struct mm_struct *mm;
	struct task_struct *owner;
};

/* Control operations briefly attach while constructing VMAs. A bound
 * vCPU keeps the attachment across regular Linux system calls.
 */
struct gflux_attachment {
	struct mm_struct *origin;
#ifdef CONFIG_SCHED_MM_CID
	bool cid;
#endif
};

struct gflux_vcpu_binding {
	struct gflux_attachment attachment;
	struct file *file;
};

int gflux_mm_open(struct inode *inode, struct file *file);
int gflux_mm_release(struct inode *inode, struct file *file);

int gflux_mm_init(void);
struct mm_struct *gflux_mm_alloc(struct mm_struct *control_mm);
void gflux_mm_switch(struct mm_struct *next, struct gflux_attachment *a);
void gflux_mm_attach(struct gflux_attachment *a, struct mm_struct *mm);
void gflux_mm_detach(struct gflux_attachment *a);

int gflux_register_ram(struct gflux_mm_ctx *ctx, unsigned long bytes);
int gflux_map_ram(struct gflux_mm_ctx *ctx);

int gflux_aspace_create(struct gflux_mm_ctx *ctx);
int gflux_aspace_destroy(struct gflux_mm_ctx *ctx, u32 key);
void gflux_aspace_destroy_all(struct gflux_mm_ctx *ctx);
struct gflux_aspace *gflux_aspace_get(struct gflux_mm_ctx *ctx, u32 key);
void gflux_aspace_put(struct gflux_aspace *aspace);
int gflux_aspace_map(struct gflux_mm_ctx *ctx, unsigned int cmd,
		     const struct gflux_detach_mapping *map);
int gflux_aspace_bind(struct file *file, u32 key);

#endif
