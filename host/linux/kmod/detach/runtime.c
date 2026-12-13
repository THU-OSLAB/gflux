// SPDX-License-Identifier: GPL-2.0
/* Runtime objects have identical VAs in each execution mm. The control
 * process retains its own loader, pthread stacks, TLS and callbacks.
 */
#include <linux/file.h>
#include <linux/fs.h>
#include <linux/mm.h>
#include <linux/mman.h>
#include <linux/shmem_fs.h>
#include <linux/slab.h>
#include <gflux/linux/abi.h>
#include <gflux/linux/layout.h>
#include "mm.h"
#include "entry/detach.h"

struct image_segment {
	struct list_head list;
	struct file *file;
	unsigned long start, length, offset, prot;
};

void gflux_runtime_destroy(struct gflux_mm_ctx *ctx)
{
	struct image_segment *seg, *next;

	list_for_each_entry_safe(seg, next, &ctx->images, list) {
		list_del(&seg->list);
		fput(seg->file);
		kfree(seg);
	}
	xa_destroy(&ctx->vmalloc);
	if (ctx->landing)
		fput(ctx->landing);
}

/* The host has finished relocations. Writable PT_LOADs are shared
 * instance shmem, immutable segments borrow the original ELF file.
 */
int gflux_runtime_register(struct gflux_mm_ctx *ctx, unsigned long end)
{
	struct mm_struct *mm = ctx->control_mm;
	VMA_ITERATOR(iter, mm, GFLUX_IMAGE_BASE);
	struct vm_area_struct *vma;
	struct file *landing;
	int ret = -EINVAL;

	if (!PAGE_ALIGNED(end) || end <= GFLUX_IMAGE_BASE || end > GFLUX_IMAGE_END)
		return -EINVAL;
	mutex_lock(&ctx->runtime_lock);
	if (ctx->landing || ctx->ram || !xa_empty(&ctx->vcpus)) {
		ret = -EBUSY;
		goto out;
	}
	mmap_read_lock(mm);
	for_each_vma_range(iter, vma, end) {
		struct image_segment *seg;
		unsigned long flags = vma->vm_flags;

		if (vma->vm_start < GFLUX_IMAGE_BASE || vma->vm_end > end ||
		    !vma->vm_file || !(flags & VM_READ) ||
		    ((flags & VM_WRITE) && ((flags & VM_EXEC) || !(flags & VM_SHARED) ||
					   !shmem_file(vma->vm_file))))
			goto fail;
		seg = kzalloc(sizeof(*seg), GFP_KERNEL);
		if (!seg) {
			ret = -ENOMEM;
			goto fail;
		}
		seg->file = get_file(vma->vm_file);
		seg->start = vma->vm_start;
		seg->length = vma->vm_end - vma->vm_start;
		seg->offset = vma->vm_pgoff << PAGE_SHIFT;
		seg->prot = PROT_READ | (flags & VM_WRITE ? PROT_WRITE : 0) |
			    (flags & VM_EXEC ? PROT_EXEC : 0);
		list_add_tail(&seg->list, &ctx->images);
	}
	if (list_empty(&ctx->images))
		goto fail;
	mmap_read_unlock(mm);
	landing = gflux_landing_create();
	if (IS_ERR(landing)) {
		ret = PTR_ERR(landing);
		goto unwind;
	}
	ctx->landing = landing;
	ret = 0;
	goto out;
fail:
	mmap_read_unlock(mm);
unwind:
	gflux_runtime_destroy(ctx);
out:
	mutex_unlock(&ctx->runtime_lock);
	return ret;
}

/* A vmalloc extent may span many guest publication batches. Rebuild
 * only the registered pages and coalesce adjacent shmem offsets with
 * equal protections. Holes and partial unmaps break the run.
 */
static int map_vmalloc(struct gflux_mm_ctx *ctx)
{
	unsigned long index = 0;
	void *item;

	while ((item = xa_find(&ctx->vmalloc, &index, ULONG_MAX, XA_PRESENT))) {
		unsigned long base = index;
		unsigned long value = xa_to_value(item);
		unsigned long length = PAGE_SIZE;
		int ret;

		while (xa_load(&ctx->vmalloc, ++index) == xa_mk_value(value + length))
			length += PAGE_SIZE;
		ret = gflux_map_supervisor(ctx->ram, base << PAGE_SHIFT, length,
					   value & PAGE_MASK, value & ~PAGE_MASK, true);
		if (ret)
			return ret;
	}
	return 0;
}

int gflux_runtime_map(struct gflux_mm_ctx *ctx)
{
	struct image_segment *seg;
	int ret;

	lockdep_assert_held(&ctx->runtime_lock);
	list_for_each_entry(seg, &ctx->images, list) {
		ret = gflux_map_supervisor(seg->file, seg->start, seg->length,
					   seg->offset, seg->prot, seg->prot & PROT_WRITE);
		if (ret)
			return ret;
	}
	ret = map_vmalloc(ctx);
	return ret ?: gflux_landing_map(ctx);
}

static int edit_window(struct gflux_mm_ctx *ctx, struct mm_struct *mm,
		       const struct gflux_vmalloc_map *map, bool remove)
{
	unsigned long length = (unsigned long)map->nr << PAGE_SHIFT;
	unsigned long offset = map->hva - GFLUX_PHYS_BASE;
	struct gflux_attachment a = {};
	long result;

	gflux_mm_attach(&a, mm);
	if (remove) {
		result = vm_munmap(map->va, length);
	} else if (mm == ctx->control_mm) {
		result = vm_mmap(ctx->ram, map->va, length, map->prot,
				 MAP_SHARED | MAP_FIXED_NOREPLACE, offset);
		if (!IS_ERR_VALUE(result))
			result = 0;
	} else {
		result = gflux_map_supervisor(ctx->ram, map->va, length, offset, map->prot, true);
	}
	gflux_mm_detach(&a);
	return result;
}

/* Publish to all live mms before returning to guest MM. A partial unmap
 * also changes the index used when the next guest process is created.
 */
int gflux_runtime_vmalloc(struct gflux_mm_ctx *ctx, unsigned int cmd, unsigned long arg)
{
	struct gflux_vmalloc_map map;
	struct gflux_aspace *aspace;
	bool remove = cmd == GFLUX_DETACH_VUNMAP;
	unsigned long first, len, off, i;
	int ret;

	if (copy_from_user(&map, (void __user *)arg, sizeof(map)))
		return -EFAULT;
	len = (unsigned long)map.nr << PAGE_SHIFT;
	first = map.va >> PAGE_SHIFT;
	off = map.hva - GFLUX_PHYS_BASE;
	if (!len || !PAGE_ALIGNED(map.va) || map.va < GFLUX_VMALLOC_START ||
	    map.va >= GFLUX_VMALLOC_END || len > GFLUX_VMALLOC_END - map.va)
		return -EINVAL;
	if (!remove && (map.nr > 32 || !PAGE_ALIGNED(off) || off >= ctx->bytes ||
			len > ctx->bytes - off || !(map.prot & PROT_READ) ||
			(map.prot & ~(PROT_READ | PROT_WRITE | PROT_EXEC))))
		return -EINVAL;

	mutex_lock(&ctx->runtime_lock);
	if (!remove) {
		for (i = 0; i < map.nr; i++) {
			void *item = xa_mk_value((off + (i << PAGE_SHIFT)) | map.prot);

			ret = xa_insert(&ctx->vmalloc, first + i, item, GFP_KERNEL);
			if (ret)
				goto rollback;
		}
	}
	ret = edit_window(ctx, ctx->control_mm, &map, remove);
	if (ret)
		goto rollback;
	list_for_each_entry(aspace, &ctx->live, runtime) {
		ret = edit_window(ctx, aspace->mm, &map, remove);
		if (ret) {
			if (remove)
				goto out;
			list_for_each_entry_continue_reverse(aspace, &ctx->live, runtime)
				edit_window(ctx, aspace->mm, &map, true);
			edit_window(ctx, ctx->control_mm, &map, true);
			goto rollback;
		}
	}
	if (remove)
		for (i = 0; i < map.nr; i++)
			xa_erase(&ctx->vmalloc, first + i);
	goto out;
rollback:
	if (!remove)
		while (i)
			xa_erase(&ctx->vmalloc, first + --i);
out:
	mutex_unlock(&ctx->runtime_lock);
	return ret;
}
