/* Bootstrap VMA snapshot and execution template. */

#define pr_fmt(fmt) "gflux_mm: " fmt

#include "lifecycle.h"

void gflux_mm_ranges_clear(struct list_head *head)
{
	struct gflux_mm_range *range, *tmp;

	list_for_each_entry_safe(range, tmp, head, list) {
		list_del(&range->list);
		if (range->file)
			fput(range->file);
		kfree(range);
	}
}

static struct gflux_mm_range *gflux_mm_range_from_vma(struct vm_area_struct *vma,
						 gfp_t gfp)
{
	struct gflux_mm_range *range;

	range = kmalloc(sizeof(*range), gfp);
	if (!range)
		return NULL;

	range->start = vma->vm_start;
	range->end = vma->vm_end;
	range->pgoff = vma->vm_pgoff;
	range->flags = vma->vm_flags;
	range->file = vma->vm_file;
	if (range->file)
		get_file(range->file);

	return range;
}

bool gflux_mm_range_list_overlaps(struct list_head *head,
					unsigned long start, unsigned long end)
{
	struct gflux_mm_range *range;

	list_for_each_entry(range, head, list) {
		if (start < range->end && end > range->start)
			return true;
	}

	return false;
}

static int gflux_mm_ranges_snapshot(struct mm_struct *mm, struct list_head *head)
{
	struct vma_iterator vmi;
	struct vm_area_struct *vma;
	struct gflux_mm_range *range;
	int err = 0;

	if (mmap_read_lock_killable(mm))
		return -EINTR;

	vma_iter_init(&vmi, mm, 0);
	for_each_vma(vmi, vma) {
		range = gflux_mm_range_from_vma(vma, GFP_KERNEL);
		if (!range) {
			err = -ENOMEM;
			break;
		}
		list_add_tail(&range->list, head);
	}

	if (err)
		gflux_mm_ranges_clear(head);

	mmap_read_unlock(mm);

	return err;
}

int gflux_mm_record_base_maps(struct gflux_mm_ctx *ctx,
					 struct mm_struct *mm)
{
	LIST_HEAD(ranges);
	struct mm_struct *exec_mm;
	int err;

	err = gflux_mm_ranges_snapshot(mm, &ranges);
	if (err)
		return err;

	/*
	 * END_MAP_SHARED is the runtime/application boundary. Capture execution
	 * infrastructure once, before ELF loading can add application mappings.
	 */
	mutex_lock(&ctx->lock);
	if (ctx->exec_mm) {
		err = -EBUSY;
		goto out;
	}
	/* VM_DONTCOPY keeps projections out of the execution template. */
	exec_mm = gflux_dup_mm(current, mm);
	err = exec_mm ? 0 : -ENOMEM;
	if (err)
		goto out;
	ctx->exec_mm = exec_mm;
	gflux_mm_ranges_clear(&ctx->base_maps);
	list_splice_tail_init(&ranges, &ctx->base_maps);
	/* Immutable until the last context reference is released. */
	smp_store_release(&ctx->base_maps_ready, true);
out:
	mutex_unlock(&ctx->lock);
	gflux_mm_ranges_clear(&ranges);
	return err;
}
