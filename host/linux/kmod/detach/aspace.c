// SPDX-License-Identifier: GPL-2.0
/* Each published aspace owns a Linux mm independently of the bound host threads. */
#include <linux/mm.h>
#include <linux/sched/mm.h>
#include <linux/sched/task.h>
#include <linux/slab.h>
#include "aspace.h"
#include "vcpu.h"

/* Keep the creating task alive for the mm's memory accounting, even
 * when another host thread runs the last service or destroys the key.
 */
static void aspace_release(struct kref *ref)
{
	struct gflux_aspace *aspace = container_of(ref, struct gflux_aspace, refs);

	mutex_lock(&aspace->ctx->runtime_lock);
	list_del(&aspace->runtime);
	mutex_unlock(&aspace->ctx->runtime_lock);
	if (aspace->key)
		pr_debug("released aspace: key=%u\n", aspace->key);
	mmput(aspace->mm);
	put_task_struct(aspace->owner);
	kfree_rcu(aspace, rcu);
}

void gflux_aspace_put(struct gflux_aspace *aspace)
{
	kref_put(&aspace->refs, aspace_release);
}

int gflux_aspace_create(struct gflux_mm_ctx *ctx, unsigned long parent)
{
	struct mm_struct *control_mm = ctx->control_mm;
	struct gflux_aspace *aspace;
	struct gflux_attachment a = {};
	struct mm_struct *mm;
	int ret;

	if (parent) {
		struct gflux_vcpu *vcpu = gflux_current_vcpu(ctx);

		if (!ctx->landing || !vcpu || !vcpu->aspace ||
		    vcpu->aspace->key != parent || vcpu->aspace->mm != current->mm)
			return -EXDEV;
	}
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
	aspace->ctx = ctx;
	INIT_LIST_HEAD(&aspace->runtime);
	mutex_init(&aspace->mappings);
	aspace->owner = get_task_struct(current);
	aspace->mm = mm;
	kref_init(&aspace->refs);
	mutex_lock(&ctx->runtime_lock);
	gflux_mm_attach(&a, mm);
	ret = gflux_map_ram(ctx);
	if (!ret && ctx->landing)
		ret = gflux_runtime_map(ctx);
	gflux_mm_detach(&a);
	if (!ret && parent)
		ret = gflux_inherit_runtime(mm);
	if (!ret)
		list_add_tail(&aspace->runtime, &ctx->live);
	mutex_unlock(&ctx->runtime_lock);
	if (!ret) {
		kref_get(&aspace->refs);
		ret = xa_alloc_cyclic(&ctx->aspaces, &aspace->key, aspace, XA_LIMIT(1, INT_MAX),
				      &ctx->next_aspace_id, GFP_KERNEL);
		if (ret < 0)
			gflux_aspace_put(aspace);
		else {
			ret = aspace->key;
			pr_debug("created aspace: key=%u\n", ret);
		}
	}
	gflux_aspace_put(aspace);
	return ret;
}

int gflux_aspace_destroy(struct gflux_mm_ctx *ctx, unsigned long key)
{
	struct gflux_aspace *aspace;

	if (!key || key > INT_MAX)
		return -EINVAL;
	aspace = xa_erase(&ctx->aspaces, key);
	if (!aspace)
		return -ENOENT;
	gflux_aspace_put(aspace);
	return 0;
}

void gflux_aspace_destroy_all(struct gflux_mm_ctx *ctx)
{
	struct gflux_aspace *aspace;
	unsigned long index;

	xa_for_each(&ctx->aspaces, index, aspace)
		gflux_aspace_destroy(ctx, index);
	xa_destroy(&ctx->aspaces);
}
