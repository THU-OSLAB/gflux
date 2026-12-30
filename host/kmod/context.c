// SPDX-License-Identifier: GPL-2.0
/* Per-instance context lifecycle for one host mm. */
#include <linux/file.h>
#include <linux/fs.h>
#include <linux/sched/mm.h>
#include <linux/slab.h>
#include <gflux/layout.h>

#include "mm.h"
#include "switcher.h"

int gflux_mm_open(struct inode *inode, struct file *file)
{
	struct gflux_mm_ctx *ctx;
	int ret;

	/* A registered host thread already belongs to a guest instance. */
	if (raw_cpu_read(gflux_switcher_cpu.vcpu))
		return -EBUSY;
	ctx = kzalloc(sizeof(*ctx), GFP_KERNEL);
	if (!ctx)
		return -ENOMEM;
	/* The file may outlive the VMAs; it does not keep them alive. */
	ctx->mm = current->mm;
	mmgrab(ctx->mm);
	xa_init_flags(&ctx->aspaces, XA_FLAGS_ALLOC);
	gflux_vcpus_init(ctx);
	gflux_host_events_init(ctx);
	/* The host mapping of guest RAM can be invalidated at any time. */
	ret = gflux_aspace_notifier_register(ctx);
	if (ret) {
		xa_destroy(&ctx->host_events.bindings);
		xa_destroy(&ctx->vcpus);
		xa_destroy(&ctx->aspaces);
		mmdrop(ctx->mm);
		kfree(ctx);
		return ret;
	}
	file->private_data = ctx;
	return 0;
}

/*
 * Teardown order:
 *  1. Mark ctx->dead so new publications fail.
 *  2. Remove host event bindings while target vCPUs are still live.
 *  3. Release every vCPU (unloading switcher state on all CPUs via IPI).
 *  4. Destroy all application roots while the mmu_notifier is still active.
 *  5. Unregister the mmu_notifier and drop the mm reference.
 */
int gflux_mm_release(struct inode *inode, struct file *file)
{
	struct gflux_mm_ctx *ctx = file->private_data;
	struct gflux_vcpu *vcpu;
	unsigned long index;

	WRITE_ONCE(ctx->dead, true);
	gflux_host_event_destroy(ctx);
	xa_for_each(&ctx->vcpus, index, vcpu)
		gflux_vcpu_release(vcpu);
	xa_destroy(&ctx->vcpus);
	gflux_aspace_destroy_all(ctx);
	mmu_notifier_unregister(&ctx->notifier, ctx->mm);
	mmdrop(ctx->mm);
	kfree(ctx);
	return 0;
}
