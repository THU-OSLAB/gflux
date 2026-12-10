/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _GFLUX_KMOD_MM_H
#define _GFLUX_KMOD_MM_H

#include <linux/list.h>
#include <linux/mmu_notifier.h>
#include <linux/mutex.h>
#include <linux/types.h>
#include <linux/xarray.h>

struct file;
struct inode;
struct mm_struct;
struct gflux_aspace;
struct gflux_thread;

/* Only the owning host thread changes its binding. */
struct gflux_host_thread {
	struct pid *owner;
	struct gflux_aspace *active;
	struct gflux_thread *thread;
};

/* Host descriptor event bindings; entries are private to mm/host_event.c. */
#define GFLUX_HOST_EVENTS_MAX 64

struct gflux_host_event_table {
	struct list_head list;
	struct mutex lock;
	unsigned int count;
};

struct gflux_mm_ctx {
	struct mm_struct *mm;
	struct xarray aspaces;
	struct xarray host_threads;
	/* Guest CPU number to host thread, for posting guest vectors. */
	struct xarray guest_cpus;
	/* Host descriptor readiness bound to guest event vectors. */
	struct gflux_host_event_table host_events;
	u32 next_aspace_id;
	unsigned long ram_end;
	/*
	 * Host invalidation of the guest RAM window. A publication snapshots
	 * invalidate_seq before GUP and commits only if neither the sequence nor
	 * the in-progress count changed; see aspace.c.
	 */
	struct mmu_notifier notifier;
	spinlock_t invalidate_lock;
	u64 invalidate_seq;
	unsigned int invalidate_in_progress;
	/* Set for the rest of the context lifetime before teardown starts. */
	bool dead;
};

int gflux_mm_open(struct inode *inode, struct file *file);
int gflux_mm_release(struct inode *inode, struct file *file);
struct gflux_host_thread *gflux_host_thread_register(struct gflux_mm_ctx *ctx);
int gflux_aspace_bind(struct gflux_mm_ctx *ctx, unsigned long id);
int gflux_map_vmalloc(struct gflux_mm_ctx *ctx, unsigned long arg);
int gflux_host_event_bind(struct gflux_mm_ctx *ctx, unsigned long arg);
int gflux_host_event_unbind(struct gflux_mm_ctx *ctx, unsigned long arg);
void gflux_host_event_destroy(struct gflux_mm_ctx *ctx);

#endif /* _GFLUX_KMOD_MM_H */
