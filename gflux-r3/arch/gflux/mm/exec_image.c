// SPDX-License-Identifier: GPL-2.0
/* Opt-in prototype: sealed source -> immutable shmem execution backing.
 * Only an unpublished, non-fixed mmap may be replaced. Normal Linux VMAs,
 * shmem faults, COW, UFFD and fork decide how and when PTEs are installed.
 */
#include <linux/file.h>
#include <linux/fs.h>
#include <linux/memfd.h>
#include <linux/mm.h>
#include <linux/mman.h>
#include <linux/pagewalk.h>
#include <linux/rmap.h>
#include <linux/rcupdate.h>
#include <linux/security.h>
#include <linux/shmem_fs.h>
#include <linux/slab.h>
#include <linux/userfaultfd_k.h>
#include <linux/xarray.h>
#include <linux/workqueue.h>

#include <asm/exec_image.h>
#include <asm/rewrite.h>

#define IMAGE_MAX_PAGES 4096
#define IMAGE_SEALS (F_SEAL_WRITE | F_SEAL_GROW | F_SEAL_SHRINK | F_SEAL_SEAL)

struct image_page {
	struct page *page;
	unsigned long address;
};

struct exec_image {
	struct rcu_work free_work;
	struct file_operations operations;
	const struct file_operations *backing_operations;
	struct file *source;
	pgoff_t offset;
	unsigned int count;
	struct image_page pages[];
};

/* Published bindings are immutable. RCU protects lockless admission lookups;
 * retirement retains page pins until readers finish, preventing PFN reuse ABA.
 */
static DEFINE_XARRAY(image_pages);

bool gflux_exec_image_admitted(struct page *page, unsigned long address)
{
	struct image_page *binding;
	bool admitted;

	rcu_read_lock();
	binding = xa_load(&image_pages, page_to_pfn(page));
	admitted = binding && binding->page == page && binding->address == address;
	rcu_read_unlock();
	return admitted;
}

static void free_image_work(struct work_struct *work)
{
	struct exec_image *image = container_of(to_rcu_work(work), struct exec_image, free_work);
	unsigned int i;

	for (i = 0; i < image->count; i++)
		if (image->pages[i].page) put_page(image->pages[i].page);
	fput(image->source);
	kvfree(image);
}

static void free_image(struct exec_image *image)
{
	unsigned int i;

	for (i = 0; i < image->count; i++)
		if (image->pages[i].page)
			xa_erase(&image_pages, page_to_pfn(image->pages[i].page));
	/* Large images and final fput may sleep; do not reclaim them in an RCU
	 * softirq. No mm/root capability is held by this deferred backing release.
	 */
	INIT_RCU_WORK(&image->free_work, free_image_work);
	queue_rcu_work(system_unbound_wq, &image->free_work);
}

static int image_release(struct inode *inode, struct file *file)
{
	struct exec_image *image = container_of(file->f_op, struct exec_image, operations);
	int error = 0;

	/* __fput reads f_op again after ->release. Restore the original owner
	 * before freeing this per-file operations table; its module ref is unchanged.
	 */
	file->f_op = image->backing_operations;
	if (file->f_op->release)
		error = file->f_op->release(inode, file);
	free_image(image);
	return error;
}

static int image_mmap(struct file *file, struct vm_area_struct *vma)
{
	struct exec_image *image = container_of(file->f_op, struct exec_image, operations);

	vm_flags_set(vma, VM_NOHUGEPAGE);
	return image->backing_operations->mmap(file, vma);
}

static bool is_image(struct file *file)
{
	return file && file->f_op->release == image_release;
}

/* Edge/residual validation must not require a child PTE to be present.
 * mmap_lock pins the VMA/file; read only the immutable admitted backing,
 * never fault application memory or bypass an existing private COW page.
 */
bool gflux_exec_image_read(struct vm_area_struct *vma, unsigned long address,
			   void *bytes, size_t length)
{
	struct exec_image *image;
	pgoff_t index;

	if (!is_image(vma->vm_file) || vma->anon_vma ||
	    address < vma->vm_start || address >= vma->vm_end ||
	    length > vma->vm_end - address || length > PAGE_SIZE - offset_in_page(address))
		return false;
	image = container_of(vma->vm_file->f_op, struct exec_image, operations);
	index = vma->vm_pgoff + ((address - vma->vm_start) >> PAGE_SHIFT);
	if (index < image->offset || index - image->offset >= image->count)
		return false;
	index -= image->offset;
	if (image->pages[index].address != (address & PAGE_MASK))
		return false;
	memcpy(bytes, page_address(image->pages[index].page) + offset_in_page(address), length);
	return true;
}

static bool eligible(struct vm_area_struct *vma, unsigned long start, unsigned long end)
{
	long seals;
	u64 offset, size;

	if (!vma || vma->vm_start != start || vma->vm_end != end || !vma->vm_file ||
	    is_image(vma->vm_file) || !shmem_file(vma->vm_file) ||
	    (vma->vm_flags & (VM_READ | VM_WRITE | VM_EXEC)) != (VM_READ | VM_EXEC) ||
	    (vma->vm_flags & (VM_SHARED | VM_SPECIAL | VM_LOCKED | VM_LOCKONFAULT |
			     VM_HUGETLB | VM_GROWSDOWN | VM_DONTCOPY)) ||
	    userfaultfd_armed(vma))
		return false;
	seals = memfd_fcntl(vma->vm_file, F_GET_SEALS, 0);
	if (vma->vm_pgoff > (U64_MAX >> PAGE_SHIFT))
		return false;
	offset = (u64)vma->vm_pgoff << PAGE_SHIFT;
	size = i_size_read(file_inode(vma->vm_file));
	return seals >= 0 && (seals & IMAGE_SEALS) == IMAGE_SEALS &&
		offset <= size && end - start <= size - offset;
}

struct source_pages {
	unsigned long start;
	struct page **pages;
};

static int pin_pte(pte_t *ptep, unsigned long addr, unsigned long end,
		   struct mm_walk *walk)
{
	struct source_pages *source = walk->private;
	pte_t pte = READ_ONCE(*ptep);
	struct page *page;

	if (!pte_present(pte) || !pte_exec(pte) ||
	    (pte_val(pte) & (_PAGE_RW | _PAGE_XOL | _PAGE_UFFD_WP | _PAGE_NX)))
		return -EAGAIN;
	page = vm_normal_page(walk->vma, addr, pte);
	if (!page || PageCompound(page))
		return -EAGAIN;
	/* walk_page_range holds the PTL. No faultable user copy is needed. */
	get_page(page);
	source->pages[(addr - source->start) >> PAGE_SHIFT] = page;
	return 0;
}

static int pin_pmd(pmd_t *pmd, unsigned long addr, unsigned long end,
		   struct mm_walk *walk)
{
	return pmd_leaf(*pmd) ? -EAGAIN : 0;
}

static int pin_hole(unsigned long addr, unsigned long end, int depth, struct mm_walk *walk)
{
	return -EAGAIN;
}

static const struct mm_walk_ops pin_ops = {
	.pte_entry = pin_pte, .pmd_entry = pin_pmd, .pte_hole = pin_hole,
};

static struct file *build_image(struct file *source, pgoff_t offset,
		unsigned long start, unsigned int count, struct page **pages)
{
	struct exec_image *image;
	struct file *file;
	loff_t position = (loff_t)offset << PAGE_SHIFT;
	unsigned int i;
	int error = -ENOMEM;

	image = kvzalloc(struct_size(image, pages, count), GFP_KERNEL);
	if (!image)
		return ERR_PTR(-ENOMEM);
	image->source = get_file(source);
	image->offset = offset;
	image->count = count;
	/* Preserve file offsets, including for later anonymous COW rmap indices.
	 * Leading holes remain sparse and consume no snapshot pages.
	 */
	file = shmem_kernel_file_setup("gflux-exec-image",
		position + ((loff_t)count << PAGE_SHIFT), VM_NORESERVE);
	if (IS_ERR(file)) {
		error = PTR_ERR(file);
		goto fail_image;
	}
	for (i = 0; i < count; i++) {
		struct page *page;
		ssize_t written = kernel_write(file, page_address(pages[i]), PAGE_SIZE, &position);

		if (written != PAGE_SIZE) {
			error = written < 0 ? written : -EIO;
			goto fail_file;
		}
		page = shmem_read_mapping_page_gfp(file->f_mapping, offset + i, GFP_KERNEL);
		if (IS_ERR(page)) {
			error = PTR_ERR(page);
			goto fail_file;
		}
		if (PageCompound(page)) {
			put_page(page);
			error = -EOPNOTSUPP;
			goto fail_file;
		}
		image->pages[i].address = start + (unsigned long)i * PAGE_SIZE;
		image->pages[i].page = page;
		error = xa_insert(&image_pages, page_to_pfn(page), &image->pages[i], GFP_KERNEL);
		if (error) {
			image->pages[i].page = NULL;
			put_page(page);
			goto fail_file;
		}
	}
	/* No fd or mapping has exposed this new kernel-owned file. Seal the
	 * completed contents before publishing a VMA; no mutable alias survives.
	 */
	inode_lock(file_inode(file));
	SHMEM_I(file_inode(file))->seals = IMAGE_SEALS;
	inode_unlock(file_inode(file));
	image->backing_operations = file->f_op;
	image->operations = *file->f_op;
	image->operations.release = image_release;
	image->operations.mmap = image_mmap;
	file->f_op = &image->operations;
	return file;

fail_file:
	fput(file);
fail_image:
	free_image(image);
	return ERR_PTR(error);
}

int gflux_exec_image_publish(unsigned long start, unsigned long length)
{
	struct mm_struct *mm = current->mm;
	struct vm_area_struct *vma;
	struct source_pages source = { .start = start };
	struct gflux_rewrite_state *saved = NULL;
	struct file *original = NULL, *image;
	pgoff_t offset = 0;
	unsigned long result, populate;
	unsigned int count = length >> PAGE_SHIFT, i;
	LIST_HEAD(uf);
	int error = 0;

	lockdep_assert_held(&mm->context.host_rewrite_mutex);
	if (!length || !PAGE_ALIGNED(length) || length / PAGE_SIZE > IMAGE_MAX_PAGES)
		return 0;
	source.pages = kvcalloc(count, sizeof(*source.pages), GFP_KERNEL);
	if (!source.pages)
		return 0;
	mmap_write_lock(mm);
	vma = find_vma(mm, start);
	if (eligible(vma, start, start + length)) {
		original = get_file(vma->vm_file);
		offset = vma->vm_pgoff;
		error = walk_page_range(mm, start, start + length, &pin_ops, &source);
	}
	mmap_write_unlock(mm);
	if (!original || error)
		goto fallback;
	image = build_image(original, offset, start, count, source.pages);
	if (IS_ERR(image))
		goto fallback;
	if (gflux_rewrite_checkpoint(mm, &saved)) {
		fput(image);
		goto fallback;
	}
	/* The only fallible destructive step operates on this syscall's fresh,
	 * unpublished mmap. Its caller removes the range on failure, as before.
	 */
	mmap_write_lock(mm);
	vma = find_vma(mm, start);
	if (!eligible(vma, start, start + length) || vma->vm_file != original ||
	    vma->vm_pgoff != offset) {
		mmap_write_unlock(mm);
		gflux_rewrite_checkpoint_finish(mm, saved, false);
		fput(image);
		goto fallback;
	}
	error = security_mmap_file(image, PROT_READ | PROT_EXEC, MAP_PRIVATE | MAP_FIXED);
	if (!error) {
		result = do_mmap(image, start, length, PROT_READ | PROT_EXEC,
			MAP_PRIVATE | MAP_FIXED, 0, offset, &populate, &uf);
		error = IS_ERR_VALUE(result) ? (long)result : 0;
		BUG_ON(!error && result != start);
	}
	/* Registration could not race under mmap write lock; no UFFD event wait
	 * may be introduced inside this rewrite transaction.
	 */
	BUG_ON(!list_empty(&uf));
	gflux_rewrite_checkpoint_finish(mm, saved, !error);
	mmap_write_unlock(mm);
	fput(image);
	goto out;
fallback:
	error = 0; /* Optional conversion failed before publication; keep old RX. */
out:
	for (i = 0; i < count; i++)
		if (source.pages[i]) put_page(source.pages[i]);
	kvfree(source.pages);
	if (original) fput(original);
	return error;
}

void gflux_exec_image_restore_file(unsigned long start, unsigned long length)
{
	struct mm_struct *mm = current->mm;
	struct vm_area_struct *vma;
	unsigned long cursor = start, end = start + length;

	lockdep_assert_held(&mm->context.host_rewrite_mutex);
	mmap_write_lock(mm);
	while ((vma = find_vma(mm, cursor)) && vma->vm_start < end) {
		struct file *old = vma->vm_file;
		struct exec_image *image;

		cursor = vma->vm_end;
		if (!is_image(old))
			continue;
		/* The preceding RW mprotect split the range; FOLL_WRITE then copied
		 * every affected image page privately before this backing change.
		 */
		BUG_ON(vma->vm_start < start || vma->vm_end > end || !vma->anon_vma);
		image = container_of(old->f_op, struct exec_image, operations);
		get_file(old); /* Keep the image alive until both mapping locks drop. */
		vma_start_write(vma);
		i_mmap_lock_write(old->f_mapping);
		vma_interval_tree_remove(vma, &old->f_mapping->i_mmap);
		i_mmap_unlock_write(old->f_mapping);
		i_mmap_lock_write(image->source->f_mapping);
		vma_set_file(vma, image->source);
		vma_interval_tree_insert(vma, &image->source->f_mapping->i_mmap);
		i_mmap_unlock_write(image->source->f_mapping);
		fput(old);
	}
	mmap_write_unlock(mm);
}
