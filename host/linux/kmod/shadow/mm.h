/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _GFLUX_KMOD_MM_H
#define _GFLUX_KMOD_MM_H

#include <linux/list.h>
#include <linux/mmu_notifier.h>
#include <linux/mutex.h>
#include <linux/refcount.h>
#include <linux/types.h>
#include <linux/xarray.h>

#include "event.h"
#include "pgtable.h"

/* The task notifier and context hold independent references. */
struct gflux_vcpu_binding {
	refcount_t refs;
	bool released;
	struct gflux_shadow_reserve reserve;
};

struct file;
struct inode;
struct mm_struct;

struct gflux_mm_ctx {
	struct mm_struct *mm;
	struct xarray aspaces;
	/* vCPU number to registered vCPU, for posting guest vectors. */
	struct xarray vcpus;
	/* Host descriptor readiness bound to guest event vectors. */
	struct gflux_host_event_table host_events;
	u32 next_aspace_id;
	unsigned long ram_end;
#ifdef CONFIG_RING2
	/* Owns the guest kernel mappings shared by every application root. */
	struct gflux_aspace *guest;
	struct mutex entry_lock;
	struct list_head entry_pages;
#endif
	/*
	 * Host invalidation of guest mappings. A publication snapshots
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
int gflux_aspace_bind(struct gflux_mm_ctx *ctx, unsigned long id);
int gflux_map_vmalloc(struct gflux_mm_ctx *ctx, unsigned long arg);
#endif /* _GFLUX_KMOD_MM_H */
