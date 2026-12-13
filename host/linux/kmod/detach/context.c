// SPDX-License-Identifier: GPL-2.0
/* A control file owns one instance. An execution mm never inherits the
 * control process's user mappings or an implicit reference to this device.
 */
#include <linux/file.h>
#include <linux/fs.h>
#include <linux/mm.h>
#include <linux/sched/mm.h>
#include <linux/slab.h>
#include "vcpu.h"
#include "aspace.h"

int gflux_mm_open(struct inode *inode, struct file *file)
{
	struct gflux_mm_ctx *ctx = kzalloc(sizeof(*ctx), GFP_KERNEL);

	if (!ctx)
		return -ENOMEM;
	mutex_init(&ctx->runtime_lock);
	INIT_LIST_HEAD(&ctx->images);
	INIT_LIST_HEAD(&ctx->live);
	xa_init(&ctx->vmalloc);
	xa_init(&ctx->stacks);
	ctx->control_mm = current->mm;
	mmgrab(ctx->control_mm);
	xa_init_flags(&ctx->aspaces, XA_FLAGS_ALLOC1);
	gflux_vcpus_init(ctx);
	file->private_data = ctx;
	return 0;
}

int gflux_mm_release(struct inode *inode, struct file *file)
{
	struct gflux_mm_ctx *ctx = file->private_data;
	struct gflux_vcpu *vcpu;
	unsigned long index;

	gflux_host_event_destroy(ctx);
	gflux_aspace_destroy_all(ctx);
	xa_for_each(&ctx->vcpus, index, vcpu)
		gflux_vcpu_free_state(vcpu);
	xa_destroy(&ctx->vcpus);
	gflux_runtime_destroy(ctx);
	{
		struct page *page;

		xa_for_each(&ctx->stacks, index, page)
			put_page(page);
		xa_destroy(&ctx->stacks);
	}
	if (ctx->ram)
		fput(ctx->ram);
	mmdrop(ctx->control_mm);
	kfree(ctx);
	return 0;
}
