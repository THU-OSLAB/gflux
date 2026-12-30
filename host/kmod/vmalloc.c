// SPDX-License-Identifier: GPL-2.0
#include <linux/anon_inodes.h>
#include <linux/file.h>
#include <linux/hugetlb.h>
#include <linux/mman.h>
#include <linux/module.h>
#include <linux/sched/mm.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <gflux/abi.h>
#include <gflux/layout.h>

#include "mm.h"

struct vmalloc_huge_slice {
	unsigned int nr;
	bool writable;
	struct page *pages[];
};

/* A base-page slice cannot be mmap'ed directly from a hugetlb file. Its VMA
 * owns the pins for exactly as long as the raw PFNs can be used.
 */
static int vmalloc_slice_mmap(struct file *file, struct vm_area_struct *vma)
{
	struct vmalloc_huge_slice *slice = file->private_data;
	unsigned int i;

	for (i = 0; i < slice->nr; i++) {
		int ret = remap_pfn_range(vma, vma->vm_start + i * PAGE_SIZE,
					  page_to_pfn(slice->pages[i]), PAGE_SIZE,
					  vma->vm_page_prot);

		if (ret)
			return ret;
	}
	return 0;
}

static int vmalloc_slice_release(struct inode *inode, struct file *file)
{
	struct vmalloc_huge_slice *slice = file->private_data;

	unpin_user_pages_dirty_lock(slice->pages, slice->nr, slice->writable);
	kfree(slice);
	return 0;
}

static const struct file_operations vmalloc_slice_ops = {
	.owner = THIS_MODULE,
	.mmap = vmalloc_slice_mmap,
	.release = vmalloc_slice_release,
};

static struct file *vmalloc_huge_file(unsigned long hva, unsigned int nr,
				      unsigned int prot)
{
	struct vmalloc_huge_slice *slice;
	struct file *file;
	int got;

	slice = kmalloc(struct_size(slice, pages, nr), GFP_KERNEL);
	if (!slice)
		return ERR_PTR(-ENOMEM);
	slice->nr = nr;
	slice->writable = prot & PROT_WRITE;
	got = pin_user_pages_fast(hva, nr, FOLL_LONGTERM |
				  (slice->writable ? FOLL_WRITE : 0), slice->pages);
	if (got != nr) {
		if (got > 0)
			unpin_user_pages(slice->pages, got);
		kfree(slice);
		return ERR_PTR(got < 0 ? got : -EFAULT);
	}
	file = anon_inode_getfile("gflux-vmalloc", &vmalloc_slice_ops, slice, O_RDWR);
	if (IS_ERR(file)) {
		unpin_user_pages(slice->pages, nr);
		kfree(slice);
	}
	return file;
}

int gflux_map_vmalloc(struct gflux_mm_ctx *ctx, unsigned long arg)
{
	struct gflux_vmalloc_map map;
	struct mm_struct *mm = ctx->mm;
	unsigned long end = smp_load_acquire(&ctx->ram_end);
	unsigned long va, hva, left;
	int ret;

	if (copy_from_user(&map, (void __user *)arg, sizeof(map)))
		return -EFAULT;
	if (!map.nr || map.nr > GFLUX_VMALLOC_MAX_PAGES || !PAGE_ALIGNED(map.va) ||
	    map.va < GFLUX_VMALLOC_START || map.va >= GFLUX_VMALLOC_END ||
	    map.nr > (GFLUX_VMALLOC_END - map.va) >> PAGE_SHIFT ||
	    !PAGE_ALIGNED(map.hva) || map.hva < GFLUX_PHYS_BASE || map.hva >= end ||
	    map.nr > (end - map.hva) >> PAGE_SHIFT || !(map.prot & PROT_READ) ||
	    (map.prot & ~(PROT_READ | PROT_WRITE | PROT_EXEC)))
		return -EINVAL;

	va = map.va;
	hva = map.hva;
	left = (unsigned long)map.nr << PAGE_SHIFT;
	while (left) {
		struct vm_area_struct *vma;
		struct file *file;
		unsigned long n, offset, result;
		bool hugetlb;

		mmap_read_lock(mm);
		vma = vma_lookup(mm, hva);
		if (!vma || !vma->vm_file || !(vma->vm_flags & VM_SHARED)) {
			mmap_read_unlock(mm);
			ret = -EINVAL;
			goto rollback;
		}
		file = get_file(vma->vm_file);
		n = min(left, vma->vm_end - hva);
		offset = (vma->vm_pgoff << PAGE_SHIFT) + hva - vma->vm_start;
		hugetlb = is_vm_hugetlb_page(vma);
		mmap_read_unlock(mm);

		/* Ordinary RAM is remapped by file offset: no PFN pin is needed. */
		if (hugetlb) {
			fput(file);
			file = vmalloc_huge_file(hva, n >> PAGE_SHIFT, map.prot);
			if (IS_ERR(file)) {
				ret = PTR_ERR(file);
				goto rollback;
			}
			offset = 0;
		}
		result = vm_mmap(file, va, n, map.prot, MAP_SHARED | MAP_FIXED_NOREPLACE, offset);
		fput(file);
		if (IS_ERR_VALUE(result)) {
			ret = result;
			goto rollback;
		}
		va += n;
		hva += n;
		left -= n;
	}
	return 0;

rollback:
	if (va != map.va)
		vm_munmap(map.va, va - map.va);
	return ret;
}
