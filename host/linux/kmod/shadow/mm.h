/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _GFLUX_KMOD_MM_H
#define _GFLUX_KMOD_MM_H

#include <linux/kref.h>
#include <linux/rcupdate.h>
#include <linux/list.h>
#include <linux/mmu_notifier.h>
#include <linux/mutex.h>
#include <linux/refcount.h>
#include <linux/types.h>
#include <linux/xarray.h>
#include <gflux/linux/switcher.h>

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
	struct rcu_head rcu;
};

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

struct gflux_aspace *gflux_aspace_alloc(void);
struct gflux_aspace *gflux_aspace_next(struct gflux_mm_ctx *ctx, unsigned long *index);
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
