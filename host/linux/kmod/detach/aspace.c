// SPDX-License-Identifier: GPL-2.0
/* Each published aspace owns a Linux mm independently of the bound host threads. */
#include <linux/mm.h>
#include <linux/sched/mm.h>
#include <linux/sched/task.h>
#include <linux/slab.h>
#include "mm.h"

/* Keep the creating task alive for the mm's memory accounting, even
 * when another host thread runs the last service or destroys the key.
 */
static void aspace_release(struct kref *ref)
{
	struct gflux_aspace *aspace = container_of(ref, struct gflux_aspace, refs);

	mmput(aspace->mm);
	put_task_struct(aspace->owner);
	kfree(aspace);
}

void gflux_aspace_put(struct gflux_aspace *aspace)
{
	kref_put(&aspace->refs, aspace_release);
}

int gflux_aspace_create(struct gflux_mm_ctx *ctx)
{
	struct mm_struct *control_mm = ctx->control_mm;
	struct gflux_aspace *aspace;
	struct gflux_attachment a = {};
	struct mm_struct *mm;
	u32 key;
	int ret;

	if (!smp_load_acquire(&ctx->ram))
		return -ENXIO;
	aspace = kzalloc(sizeof(*aspace), GFP_KERNEL);
	if (!aspace)
		return -ENOMEM;
	mm = gflux_mm_alloc(control_mm);
	if (!mm) {
		kfree(aspace);
		return -ENOMEM;
	}
	aspace->owner = get_task_struct(current);
	aspace->mm = mm;
	kref_init(&aspace->refs);
	gflux_mm_attach(&a, mm);
	ret = gflux_map_ram(ctx);
	gflux_mm_detach(&a);
	if (!ret)
		ret = xa_alloc_cyclic(&ctx->aspaces, &key, aspace, XA_LIMIT(1, INT_MAX),
				      &ctx->next_aspace_id, GFP_KERNEL);
	if (ret < 0) {
		gflux_aspace_put(aspace);
		return ret;
	}
	return key;
}

int gflux_aspace_destroy(struct gflux_mm_ctx *ctx, u32 key)
{
	struct gflux_aspace *aspace = xa_erase(&ctx->aspaces, key);

	if (!aspace)
		return -ENOENT;
	gflux_aspace_put(aspace);
	return 0;
}

struct gflux_aspace *gflux_aspace_get(struct gflux_mm_ctx *ctx, u32 key)
{
	struct gflux_aspace *aspace;

	xa_lock(&ctx->aspaces);
	aspace = xa_load(&ctx->aspaces, key);
	if (aspace)
		kref_get(&aspace->refs);
	xa_unlock(&ctx->aspaces);
	return aspace;
}

void gflux_aspace_destroy_all(struct gflux_mm_ctx *ctx)
{
	struct gflux_aspace *aspace;
	unsigned long index;

	xa_for_each(&ctx->aspaces, index, aspace)
		gflux_aspace_destroy(ctx, index);
	xa_destroy(&ctx->aspaces);
}
