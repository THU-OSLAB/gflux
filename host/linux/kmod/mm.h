/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _GFLUX_KMOD_MM_H
#define _GFLUX_KMOD_MM_H

#include <linux/list.h>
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

struct gflux_ram_slot {
	struct list_head node;
	struct file *file;
	unsigned long start;
	unsigned long end;
	pgoff_t pgoff;
};

struct gflux_mm_ctx {
	struct mm_struct *mm;
	struct mutex lock;
	struct xarray aspaces;
	struct xarray host_threads;
	/* Guest CPU number to host thread, for posting guest vectors. */
	struct xarray guest_cpus;
	u32 next_aspace_id;
	struct list_head ram_slots;
	unsigned long ram_end;
};

int gflux_mm_open(struct inode *inode, struct file *file);
int gflux_mm_release(struct inode *inode, struct file *file);
struct gflux_host_thread *gflux_host_thread_register(struct gflux_mm_ctx *ctx);
void gflux_ram_slots_clear(struct gflux_mm_ctx *ctx);
int gflux_aspace_bind(struct gflux_mm_ctx *ctx, unsigned long id);
int gflux_map_vmalloc(struct gflux_mm_ctx *ctx, unsigned long arg);
int gflux_elastic_create(unsigned long arg);

#endif /* _GFLUX_KMOD_MM_H */
