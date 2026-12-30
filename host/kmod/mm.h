/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _GFLUX_KMOD_MM_H
#define _GFLUX_KMOD_MM_H

#include <linux/cache.h>
#include <linux/kref.h>
#include <linux/list.h>
#include <linux/mmu_notifier.h>
#include <linux/rcupdate.h>
#include <linux/refcount.h>
#include <linux/types.h>
#include <linux/xarray.h>
#include <gflux/switcher.h>

#include "event.h"
#include "pgtable.h"

struct file;
struct inode;
struct mm_struct;

/*
 * One 2 MiB VA stripe of an application address space. Its XArray lock also
 * serializes shadow PTEs, reverse-map chains, and mapped_tables in the stripe.
 * Cacheline-aligned so concurrent faults on distinct stripes never false-share.
 */
struct gflux_pte_stripe {
	struct xarray rmap;
	struct list_head mapped_tables;
} ____cacheline_aligned_in_smp;

/*
 * Shadow page-table root for one guest address space.
 *
 * Lock ordering: root_lock (directory install, watermark update, destroy flag)
 * is acquired before any stripe rmap lock; revokes and destruction drop
 * root_lock before walking leaves. Never nested with ctx->invalidate_lock.
 */
struct gflux_aspace {
	/* Read-mostly fields set at creation (destroyed flips once at teardown). */
	pgd_t *root;
	u32 key;
	unsigned int nr_stripes;
	bool destroyed;

	/* Hot mutable state separated from read-mostly lookup fields. */
	atomic64_t tlb_gen ____cacheline_aligned_in_smp;
	u64 watermark;
	/* Callers that cleared leaves and have not flushed yet. */
	atomic_t pending_flushes;
	struct kref refs;
	/* Directory creation, watermark monotonic updates, and teardown flag. */
	spinlock_t root_lock;
	/* Lower-level pages allocated by this root; freed on last kref put. */
	struct list_head table_pages;
	struct rcu_head rcu;

	/* Fixed at root creation, even when more vCPUs register later. */
	struct gflux_pte_stripe stripes[];
};

/*
 * Per-guest-instance kernel state tied to one open /dev/gflux file and host mm.
 * Read-mostly registries sit apart from mmu_notifier invalidation state and
 * the host-event readiness table to prevent cross-CPU cacheline bouncing.
 */
struct gflux_mm_ctx {
	/* Read-mostly metadata and RCU-readable registries. */
	struct mm_struct *mm;
	unsigned long ram_end;
	/* Set for the rest of the context lifetime before teardown starts. */
	bool dead;
	struct xarray aspaces;
	/* vCPU number to registered vCPU, for posting guest vectors. */
	struct xarray vcpus;
	u32 next_aspace_id;
	struct mmu_notifier notifier;

	/*
	 * Host invalidation of guest mappings. A publication snapshots
	 * invalidate_seq before GUP and commits only if neither the sequence nor
	 * the in-progress count changed; see aspace.c.
	 */
	spinlock_t invalidate_lock ____cacheline_aligned_in_smp;
	u64 invalidate_seq;
	unsigned int invalidate_in_progress;

	/* Host descriptor readiness bound to guest event vectors. */
	struct gflux_host_event_table host_events ____cacheline_aligned_in_smp;
};

int gflux_mm_open(struct inode *inode, struct file *file);
int gflux_mm_release(struct inode *inode, struct file *file);
int gflux_map_vmalloc(struct gflux_mm_ctx *ctx, unsigned long arg);

void gflux_aspace_init(void);
void gflux_aspace_exit(void);
int gflux_aspace_notifier_register(struct gflux_mm_ctx *ctx);
int gflux_register_ram(struct gflux_mm_ctx *ctx, unsigned long size);
int gflux_pte_batch(struct gflux_mm_ctx *ctx, unsigned long arg);
void gflux_pte_publish_run(struct gflux_mm_ctx *ctx, struct gflux_aspace *aspace,
			   struct gflux_run_publish *shared, u32 count);

int gflux_aspace_create(struct gflux_mm_ctx *ctx);
int gflux_aspace_destroy(struct gflux_mm_ctx *ctx, unsigned long key);
void gflux_aspace_destroy_all(struct gflux_mm_ctx *ctx);
void gflux_aspace_put(struct gflux_aspace *aspace);

/* Sleepable users need their own reference. RUN instead publishes its
 * selection with IRQs disabled and participates in synchronous teardown.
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
