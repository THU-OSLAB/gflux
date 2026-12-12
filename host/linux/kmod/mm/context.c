// SPDX-License-Identifier: GPL-2.0
#include <linux/file.h>
#include <linux/fs.h>
#include <linux/sched/mm.h>
#include <linux/slab.h>
#include <gflux/linux/layout.h>

#include "../mm.h"
#include "../switcher.h"
#include "aspace.h"

int gflux_mm_open(struct inode *inode, struct file *file)
{
	struct gflux_mm_ctx *ctx = kzalloc(sizeof(*ctx), GFP_KERNEL);
	int ret;

	if (!ctx)
		return -ENOMEM;
#ifdef CONFIG_RING2
	ctx->guest = gflux_aspace_alloc();
	if (!ctx->guest) {
		kfree(ctx);
		return -ENOMEM;
	}
	mutex_init(&ctx->entry_lock);
	INIT_LIST_HEAD(&ctx->entry_pages);
	ret = gflux_entry_map(ctx);
	if (ret) {
		gflux_entry_unmap(ctx);
		gflux_aspace_put(ctx->guest);
		kfree(ctx);
		return ret;
	}
#endif
	/* The file may outlive the VMAs; it does not keep them alive. */
	ctx->mm = current->mm;
	mmgrab(ctx->mm);
	xa_init_flags(&ctx->aspaces, XA_FLAGS_ALLOC);
	xa_init(&ctx->vcpus);
	mutex_init(&ctx->host_events.lock);
	xa_init(&ctx->host_events.bindings);
	INIT_LIST_HEAD(&ctx->host_events.ready);
	spin_lock_init(&ctx->host_events.ready_lock);
	/* The host mapping of guest RAM can be invalidated at any time. */
	ret = gflux_aspace_notifier_register(ctx);
	if (ret) {
		xa_destroy(&ctx->vcpus);
		xa_destroy(&ctx->aspaces);
#ifdef CONFIG_RING2
		gflux_entry_unmap(ctx);
		gflux_aspace_put(ctx->guest);
#endif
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
	struct gflux_vcpu *vcpu;
	unsigned long index;

	/* Freeze publications and stop RUN on every CPU first. */
	WRITE_ONCE(ctx->dead, true);
	/* Drop wait entries while the threads they name are still referenced. */
	gflux_host_event_destroy(ctx);
	xa_for_each(&ctx->vcpus, index, vcpu)
		gflux_vcpu_release(vcpu);
	xa_destroy(&ctx->vcpus);
	/* Clear and flush every leaf while the notifier is still registered. */
	gflux_aspace_destroy_all(ctx);
	mmu_notifier_unregister(&ctx->notifier, ctx->mm);
#ifdef CONFIG_RING2
	/* unregister calls release and waits for outstanding invalidations. */
	gflux_entry_unmap(ctx);
	gflux_aspace_put(ctx->guest);
#endif
	mmdrop(ctx->mm);
	kfree(ctx);
	return 0;
}

int gflux_aspace_bind(struct gflux_mm_ctx *ctx, unsigned long id)
{
	struct gflux_vcpu *vcpu;
	struct gflux_aspace *old, *aspace = NULL;

	if (id > U32_MAX)
		return -EINVAL;
	vcpu = gflux_current_vcpu(ctx);
	if (!vcpu)
		return -ENOENT;
	if (id) {
		aspace = gflux_aspace_get(ctx, id);
		if (!aspace)
			return -ENOENT;
		gflux_shadow_reserve_fill(&vcpu->reserve);
#ifdef CONFIG_RING2
		/* The first instruction and stack access need the guest image
		 * and RAM. Later additions and allocation misses fault normally.
		 */
		spin_lock(&aspace->lock);
		gflux_shadow_share(aspace->root, ctx->guest->root, GFLUX_PHYS_BASE,
				   GFLUX_IMAGE_END, &vcpu->reserve);
		spin_unlock(&aspace->lock);
#endif
	}
	old = gflux_vcpu_set_aspace(vcpu, aspace);
	if (old)
		gflux_aspace_put(old);
	return 0;
}
