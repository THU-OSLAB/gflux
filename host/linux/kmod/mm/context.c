// SPDX-License-Identifier: GPL-2.0
#include <linux/file.h>
#include <linux/fs.h>
#include <linux/pid.h>
#include <linux/sched/mm.h>
#include <linux/slab.h>

#include "../mm.h"
#include "../switcher.h"
#include "aspace.h"

int gflux_mm_open(struct inode *inode, struct file *file)
{
	struct gflux_mm_ctx *ctx = kzalloc(sizeof(*ctx), GFP_KERNEL);

	if (!ctx)
		return -ENOMEM;
	/* The file may outlive the VMAs; it does not keep them alive. */
	ctx->mm = current->mm;
	mmgrab(ctx->mm);
	mutex_init(&ctx->lock);
	INIT_LIST_HEAD(&ctx->ram_slots);
	xa_init_flags(&ctx->aspaces, XA_FLAGS_ALLOC);
	xa_init(&ctx->host_threads);
	xa_init(&ctx->guest_cpus);
	file->private_data = ctx;
	return 0;
}

void gflux_ram_slots_clear(struct gflux_mm_ctx *ctx)
{
	struct gflux_ram_slot *slot, *next;

	list_for_each_entry_safe(slot, next, &ctx->ram_slots, node) {
		list_del(&slot->node);
		fput(slot->file);
		kfree(slot);
	}
}

int gflux_mm_release(struct inode *inode, struct file *file)
{
	struct gflux_mm_ctx *ctx = file->private_data;
	struct gflux_host_thread *host_thread;
	struct gflux_aspace *aspace;
	unsigned long index;

	/* Unload any switcher roots before dropping their binding references. */
	xa_for_each(&ctx->host_threads, index, host_thread) {
		if (host_thread->thread)
			gflux_thread_release(host_thread->thread);
		if (host_thread->active)
			gflux_aspace_put(host_thread->active);
		put_pid(host_thread->owner);
		kfree(host_thread);
	}
	xa_destroy(&ctx->host_threads);
	xa_destroy(&ctx->guest_cpus);
	xa_for_each(&ctx->aspaces, index, aspace)
		gflux_aspace_put(aspace);
	xa_destroy(&ctx->aspaces);
	gflux_ram_slots_clear(ctx);
	mmdrop(ctx->mm);
	kfree(ctx);
	return 0;
}

/* Key by the referenced pid object, not a recyclable numeric TID. */
struct gflux_host_thread *gflux_host_thread_register(struct gflux_mm_ctx *ctx)
{
	struct pid *pid = task_pid(current);
	unsigned long key = (unsigned long)pid;
	struct gflux_host_thread *host_thread = xa_load(&ctx->host_threads, key);
	int ret;

	if (host_thread)
		return host_thread;
	host_thread = kzalloc(sizeof(*host_thread), GFP_KERNEL);
	if (!host_thread)
		return ERR_PTR(-ENOMEM);
	host_thread->owner = get_pid(pid);
	ret = xa_insert(&ctx->host_threads, key, host_thread, GFP_KERNEL);
	if (ret) {
		put_pid(host_thread->owner);
		kfree(host_thread);
		return ERR_PTR(ret);
	}
	return host_thread;
}

int gflux_aspace_bind(struct gflux_mm_ctx *ctx, unsigned long id)
{
	struct gflux_host_thread *host_thread;
	struct gflux_aspace *old, *aspace = NULL;

	if (id > U32_MAX)
		return -EINVAL;
	host_thread = xa_load(&ctx->host_threads, (unsigned long)task_pid(current));
	if (!host_thread || !host_thread->thread)
		return -ENOENT;
	if (id) {
		aspace = gflux_aspace_get(ctx, id);
		if (!aspace)
			return -ENOENT;
	}
	if (aspace)
		gflux_publish_reserve_fill(&host_thread->thread->reserve);
	old = host_thread->active;
	host_thread->active = aspace;
	gflux_thread_set_aspace(host_thread->thread, aspace);
	if (old)
		gflux_aspace_put(old);
	return 0;
}
