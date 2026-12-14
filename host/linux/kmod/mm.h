/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _GFLUX_KMOD_MM_H
#define _GFLUX_KMOD_MM_H

#include <linux/kref.h>
#include <linux/rcupdate.h>
#include <linux/list.h>
#include <linux/mmu_notifier.h>
#include <linux/refcount.h>
#include <linux/types.h>
#include <linux/xarray.h>
#include <gflux/linux/switcher.h>

#include "event.h"
#include "pgtable.h"

struct file;
struct inode;
struct mm_struct;

/* A 2 MiB VA range belongs to one stripe. Its XArray lock also
 * protects the PTEs, slot chains and nonempty tables in that stripe.
 */
struct gflux_pte_stripe {
	struct xarray rmap;
	struct list_head mapped_tables;
} ____cacheline_aligned_in_smp;

struct gflux_aspace {
	pgd_t *root;
	u32 key;
	struct kref refs;
	/* Directory creation and address space lifetime. */
	spinlock_t root_lock;
	unsigned int nr_stripes;
	/* Lower-level pages allocated by this root. */
	struct list_head table_pages;
	u64 watermark;
	/* Callers that cleared leaves and have not flushed yet. */
	atomic_t pending_flushes;
	/* No publication succeeds any more. */
	bool sealed;
	bool destroyed;
	struct rcu_head rcu;
	/* Fixed at root creation, even when more vCPUs register later. */
	struct gflux_pte_stripe stripes[];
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

int gflux_aspace_notifier_register(struct gflux_mm_ctx *ctx);
int gflux_register_ram(struct gflux_mm_ctx *ctx, unsigned long size);
int gflux_pte_batch(struct gflux_mm_ctx *ctx, unsigned long arg);
void gflux_pte_publish_run(struct gflux_mm_ctx *ctx, struct gflux_aspace *aspace,
			   struct gflux_run_publish *shared, u32 count);

int gflux_aspace_create(struct gflux_mm_ctx *ctx);
int gflux_aspace_destroy(struct gflux_mm_ctx *ctx, unsigned long key);
void gflux_aspace_destroy_all(struct gflux_mm_ctx *ctx);
void gflux_aspace_put(struct gflux_aspace *aspace);

/* The index holds a reference until erase. RCU protects the counter
 * across a concurrent last put. The tables remain live only after a
 * successful get.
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
