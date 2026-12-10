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
	int ret;

	if (!ctx)
		return -ENOMEM;
	/* The file may outlive the VMAs; it does not keep them alive. */
	ctx->mm = current->mm;
	mmgrab(ctx->mm);
	xa_init_flags(&ctx->aspaces, XA_FLAGS_ALLOC);
	xa_init(&ctx->host_threads);
	xa_init(&ctx->guest_cpus);
	mutex_init(&ctx->host_events.lock);
	xa_init(&ctx->host_events.bindings);
	INIT_LIST_HEAD(&ctx->host_events.ready);
	spin_lock_init(&ctx->host_events.ready_lock);
	/* The host mapping of guest RAM can be invalidated at any time. */
	ret = gflux_aspace_notifier_register(ctx);
	if (ret) {
		xa_destroy(&ctx->guest_cpus);
		xa_destroy(&ctx->host_threads);
		xa_destroy(&ctx->aspaces);
		mmdrop(ctx->mm);
		kfree(ctx);
		return ret;
	}
	file->private_data = ctx;
	return 0;
}

int gflux_mm_release(struct inode *inode, struct file *file)
{
	struct gflux_mm_ctx *ctx = file->private_data;
	struct gflux_host_thread *host_thread;
	unsigned long index;

	/* Freeze publications and stop RUN on every CPU first. */
	WRITE_ONCE(ctx->dead, true);
	/* Drop wait entries while the threads they name are still referenced. */
	gflux_host_event_destroy(ctx);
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
	/* Clear and flush every leaf while the notifier is still registered. */
	gflux_aspace_destroy_all(ctx);
	mmu_notifier_unregister(&ctx->notifier, ctx->mm);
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
		gflux_shadow_reserve_fill(&host_thread->thread->reserve);
	old = host_thread->active;
	host_thread->active = aspace;
	gflux_thread_set_aspace(host_thread->thread, aspace);
	if (old)
		gflux_aspace_put(old);
	return 0;
}
