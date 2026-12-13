/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _GFLUX_DETACH_MM_H
#define _GFLUX_DETACH_MM_H

#include <linux/kref.h>
#include <linux/mutex.h>
#include <gflux/linux/mmap.h>
#include <linux/rcupdate.h>
#include <linux/mm_types.h>
#include <linux/preempt.h>
#include <linux/xarray.h>
#include <gflux/linux/detach.h>
#include "event.h"

struct gflux_vcpu;

struct gflux_aspace {
	struct gflux_mm_ctx *ctx;
	struct list_head runtime;
	struct mutex mappings;
	u64 watermark;
	u32 key;
	bool sealed;
	struct kref refs;
	struct mm_struct *mm;
	struct task_struct *owner;
	struct rcu_head rcu;
};

struct gflux_mm_ctx {
	/* Covers runtime creation and vmalloc updates, including mms whose
	 * keys have retired but whose last host thread is still attached.
	 */
	struct mutex runtime_lock;
	struct list_head images;
	struct list_head live;
	struct file *landing;
	struct xarray stacks;
	struct xarray vmalloc;
	struct mm_struct *control_mm;
	struct xarray aspaces;
	struct xarray vcpus;
	struct gflux_host_event_table host_events;
	u32 next_aspace_id;
	/* Registration publishes a stable reference to the RAM backing. */
	struct file *ram;
	unsigned long bytes;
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
	unsigned long stack;
	sigset_t signals;
	struct gflux_attachment attachment;
	struct file *file;
};

int gflux_mm_open(struct inode *inode, struct file *file);
int gflux_mm_release(struct inode *inode, struct file *file);

int gflux_mm_init(void);
int gflux_inherit_runtime(struct mm_struct *dst);
struct mm_struct *gflux_mm_alloc(struct mm_struct *control_mm);
void gflux_mm_switch(struct mm_struct *next, struct gflux_attachment *a);
void gflux_mm_attach(struct gflux_attachment *a, struct mm_struct *mm);
void gflux_mm_detach(struct gflux_attachment *a);

int gflux_register_ram(struct gflux_mm_ctx *ctx, unsigned long bytes);
int gflux_map_ram(struct gflux_mm_ctx *ctx);
int gflux_runtime_register(struct gflux_mm_ctx *ctx, unsigned long end);
void gflux_runtime_destroy(struct gflux_mm_ctx *ctx);
int gflux_runtime_map(struct gflux_mm_ctx *ctx);
int gflux_map_supervisor(struct file *file, unsigned long va, unsigned long len,
			 unsigned long offset, unsigned long prot, bool shared);
int gflux_runtime_vmalloc(struct gflux_mm_ctx *ctx, unsigned int cmd, unsigned long arg);
int gflux_pte_batch(struct gflux_mm_ctx *ctx, unsigned long arg);
int gflux_publish(struct gflux_vcpu *vcpu);

int gflux_aspace_bind(struct file *file, u32 key);
int gflux_aspace_map(struct gflux_mm_ctx *ctx, unsigned int cmd,
		     const struct gflux_detach_mapping *map);
#endif
