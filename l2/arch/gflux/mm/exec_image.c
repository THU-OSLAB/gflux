// SPDX-License-Identifier: GPL-2.0
/* Opt-in prototype: immutable source -> private builder -> immutable RX backing.
 * Only a fresh mmap or binfmt's not-yet-running mm may be replaced. Linux VMAs,
 * shmem faults, COW, UFFD and fork decide how and when PTEs are installed.
 */
#include <linux/file.h>
#include <linux/bitmap.h>
#include <linux/capability.h>
#include <linux/fs.h>
#include <linux/memfd.h>
#include <linux/mm.h>
#include <linux/mman.h>
#include <linux/mount.h>
#include <linux/rmap.h>
#include <linux/rcupdate.h>
#include <linux/security.h>
#include <linux/shmem_fs.h>
#include <asm/gflux-shmem-api.h>
#include <linux/slab.h>
#include <linux/userfaultfd_k.h>
#include <linux/xarray.h>
#include <linux/workqueue.h>

#include <asm/exec_image.h>
#include <asm/rewrite.h>

#define IMAGE_MAX_PAGES 4096
#define IMAGE_SEALS (F_SEAL_WRITE | F_SEAL_GROW | F_SEAL_SHRINK | F_SEAL_SEAL)

/* Explicit host publication contracts, pinned for this VM's lifetime. A bound
 * prevents administrative registrations from growing without limit. Neither
 * path prefixes nor a read-only bind alone establish source immutability.
 * The registry is consulted only during publication, never during fork/fault.
 */
#define IMAGE_MAX_EXPORTS 16
static DEFINE_MUTEX(export_lock);
static struct path image_exports[IMAGE_MAX_EXPORTS];
static unsigned int export_count;

int gflux_exec_image_register(unsigned long fd)
{
	struct file *file;
	unsigned int i;
	int error = 0;

	if (!capable(CAP_SYS_ADMIN))
		return -EPERM;
	if (fd > UINT_MAX)
		return -EBADF;
	file = fget_raw(fd);
	if (!file)
		return -EBADF;
	if (!S_ISDIR(file_inode(file)->i_mode) ||
	    file->f_path.dentry != file->f_path.mnt->mnt_root ||
	    strcmp(file_inode(file)->i_sb->s_type->name, "virtiofs") ||
	    !sb_rdonly(file_inode(file)->i_sb) || !__mnt_is_readonly(file->f_path.mnt)) {
		error = -EINVAL;
		goto out;
	}
	mutex_lock(&export_lock);
	for (i = 0; i < export_count; i++)
		if (image_exports[i].mnt == file->f_path.mnt)
			goto unlock;
	if (export_count == IMAGE_MAX_EXPORTS) {
		error = -ENOSPC;
		goto unlock;
	}
	image_exports[export_count] = file->f_path;
	path_get(&image_exports[export_count++]);
unlock:
	mutex_unlock(&export_lock);
out:
	fput(file);
	return error;
}

static bool immutable_source(struct file *file)
{
	unsigned int i;
	bool found = false;
	long seals;

	if (shmem_file(file)) {
		seals = memfd_fcntl(file, F_GET_SEALS, 0);
		return seals >= 0 && (seals & IMAGE_SEALS) == IMAGE_SEALS;
	}
	if (!S_ISREG(file_inode(file)->i_mode) || !sb_rdonly(file_inode(file)->i_sb) ||
	    !__mnt_is_readonly(file->f_path.mnt))
		return false;
	mutex_lock(&export_lock);
	for (i = 0; i < export_count; i++)
		if (image_exports[i].mnt == file->f_path.mnt) {
			found = true;
			break;
		}
	mutex_unlock(&export_lock);
	return found;
}

struct image_page {
	struct page *page;
	unsigned long address;
	bool direct_exec;
};

struct exec_image {
	struct rcu_work free_work;
	struct file_operations operations;
	const struct file_operations *backing_operations;
	struct file *source;
	const struct vm_operations_struct *source_vm_ops;
	pgoff_t offset;
	unsigned int count, published;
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
	admitted = binding && binding->page == page && binding->address == address &&
		binding->direct_exec;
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

	for (i = 0; i < image->published; i++)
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

static bool eligible(struct vm_area_struct *vma, unsigned long start, unsigned long end,
		     bool initial_exec)
{
	u64 offset, size;
	unsigned long permissions = VM_READ | (initial_exec ? VM_EXEC : 0);

	if (!vma || vma->vm_start > start || vma->vm_end < end || !vma->vm_file ||
	    is_image(vma->vm_file) ||
	    vma->anon_vma ||
	    (vma->vm_flags & (VM_READ | VM_WRITE | VM_EXEC)) != permissions ||
	    (vma->vm_flags & (VM_SHARED | VM_SPECIAL | VM_LOCKED | VM_LOCKONFAULT |
			     VM_HUGETLB | VM_GROWSDOWN | VM_DONTCOPY)) ||
	    userfaultfd_armed(vma) || vma->vm_private_data || !vma->vm_ops ||
	    vma->vm_ops->open || !immutable_source(vma->vm_file))
		return false;
	if (vma->vm_pgoff > (S64_MAX >> PAGE_SHIFT))
		return false;
	offset = ((u64)vma->vm_pgoff << PAGE_SHIFT) + start - vma->vm_start;
	size = i_size_read(file_inode(vma->vm_file));
	return offset <= size && end - start <= size - offset;
}

static struct file *build_image(struct file *source, pgoff_t offset,
		unsigned long start, unsigned int count, const u8 *code,
		const struct vm_operations_struct *source_vm_ops, const struct gflux_exec_policy *policy)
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
	image->source_vm_ops = source_vm_ops;
	image->offset = offset;
	image->count = count;
	/* Preserve file offsets, including for later anonymous COW rmap indices.
	 * Leading holes remain sparse and consume no snapshot pages.
	 */
	file = shmem_kernel_file_setup("gflux-exec-image",
		position + ((loff_t)count << PAGE_SHIFT), GFLUX_SHMEM_NORESERVE);
	if (IS_ERR(file)) {
		error = PTR_ERR(file);
		goto fail_image;
	}
	for (i = 0; i < count; i++) {
		struct page *page;
		ssize_t written = kernel_write(file, code + (unsigned long)i * PAGE_SIZE,
					      PAGE_SIZE, &position);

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
		image->pages[i].direct_exec = !policy->xol || !test_bit(i, policy->xol);
	}
	/* No fd or mapping has exposed this new kernel-owned file. Seal the
	 * completed contents before publishing a VMA; no mutable alias survives.
	 */
	inode_lock(file_inode(file));
	SHMEM_I(file_inode(file))->seals = IMAGE_SEALS;
	inode_unlock(file_inode(file));
	/* Verify the frozen backing equals the checked final byte stream before
	 * making any PFN admissible. The builder buffer has never had an App
	 * alias; after this point no writer mutates the image pages.
	 */
	for (i = 0; i < count; i++) {
		if (memcmp(page_address(image->pages[i].page),
			   code + (unsigned long)i * PAGE_SIZE, PAGE_SIZE)) {
			error = -EIO;
			goto fail_file;
		}
	}
	for (i = 0; i < count; i++) {
		error = xa_insert(&image_pages, page_to_pfn(image->pages[i].page),
				  &image->pages[i], GFP_KERNEL);
		if (error)
			goto fail_file;
		image->published++;
	}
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

static int prepare_image(unsigned long start, unsigned long length, bool initial_exec)
{
	struct mm_struct *mm = current->mm;
	struct vm_area_struct *vma;
	struct gflux_rewrite_state *prepared = NULL;
	struct gflux_exec_policy policy = { };
	struct file *original = NULL, *image = NULL;
	const struct vm_operations_struct *source_vm_ops = NULL;
	u8 *code = NULL;
	pgoff_t offset = 0;
	loff_t position;
	unsigned long result, populate;
	unsigned int count = length >> PAGE_SHIFT;
	bool published_range = false;
	LIST_HEAD(uf);
	int error = 0;

	lockdep_assert_held(&mm->context.rewrite_mutex);
	if (!length || !PAGE_ALIGNED(length) || length / PAGE_SIZE > IMAGE_MAX_PAGES)
		return 0;
	mmap_write_lock(mm);
	vma = find_vma(mm, start);
	if (eligible(vma, start, start + length, initial_exec)) {
		original = get_file(vma->vm_file);
		source_vm_ops = vma->vm_ops;
		offset = vma->vm_pgoff + ((start - vma->vm_start) >> PAGE_SHIFT);
	}
	mmap_write_unlock(mm);
	if (!original)
		goto fallback;
	if (initial_exec)
		gflux_exec_rewrite_range_publish(start, start + length);
	else
		gflux_rewrite_range_publish(start, start + length);
	published_range = true;
	code = kvmalloc(length, GFP_KERNEL);
	if (!code)
		goto fallback;
	position = (loff_t)offset << PAGE_SHIFT;
	if (kernel_read(original, code, length, &position) != length)
		goto fallback;
	error = gflux_rewrite_image_prepare(code, start, length, &prepared, &policy);
	if (error == -ENOMEM)
		goto fallback;
	if (error)
		goto out;
	image = build_image(original, offset, start, count, code, source_vm_ops, &policy);
	if (IS_ERR(image)) {
		image = NULL;
		goto fallback;
	}
	/* The only fallible destructive step operates on this syscall's fresh,
	 * unpublished mmap. Its caller removes the range on failure, as before.
	 */
	mmap_write_lock(mm);
	vma = find_vma(mm, start);
	if (!eligible(vma, start, start + length, initial_exec) || vma->vm_file != original ||
	    vma->vm_ops != source_vm_ops ||
	    vma->vm_pgoff + ((start - vma->vm_start) >> PAGE_SHIFT) != offset) {
		mmap_write_unlock(mm);
		goto fallback;
	}
	/* Preserve source execution policy, not merely the new shmem policy. */
	error = (vma->vm_flags & VM_MAYEXEC) ?
		security_file_mprotect(vma, PROT_READ | PROT_EXEC, PROT_READ | PROT_EXEC) : -EACCES;
	if (!error)
		error = security_mmap_file(original, PROT_READ | PROT_EXEC, MAP_PRIVATE);
	if (!error)
		error = security_mmap_file(image, PROT_READ | PROT_EXEC, MAP_PRIVATE | MAP_FIXED);
	if (!error) {
		if (IS_ENABLED(CONFIG_GFLUX_SELFTEST))
			pr_info_once("gflux execution image prepared: source_anon=0 private_builder=1 frozen_backing=1\n");
		result = do_mmap(image, start, length, PROT_READ | PROT_EXEC,
			MAP_PRIVATE | MAP_FIXED, 0, offset, &populate, &uf);
		error = IS_ERR_VALUE(result) ? (long)result : 0;
		BUG_ON(!error && result != start);
	}
	/* Registration could not race under mmap write lock; no UFFD event wait
	 * may be introduced inside this rewrite transaction.
	 */
	BUG_ON(!list_empty(&uf));
	gflux_rewrite_image_finish(mm, prepared, !error);
	prepared = NULL;
	mmap_write_unlock(mm);
	if (!error)
		error = 1; /* Handled; do not run the anonymous rewrite path. */
	goto out;
fallback:
	error = 0; /* Preparation failed before replacement; use normal admission. */
out:
	gflux_rewrite_image_finish(mm, prepared, false);
	bitmap_free(policy.xol);
	if (image) fput(image);
	kvfree(code);
	if (published_range) gflux_rewrite_range_publish(0, 0);
	if (original) fput(original);
	return error;
}

int gflux_exec_image_prepare(unsigned long start, unsigned long length)
{
	return prepare_image(start, length, false);
}

/* Only binfmt's new mm, before any application thread can run. A destructive
 * replacement failure aborts exec; public mprotect must not use this entry.
 */
int gflux_exec_image_prepare_exec(unsigned long start, unsigned long length)
{
	if (WARN_ON_ONCE(!current->in_execve))
		return -EINVAL;
	return prepare_image(start, length, true);
}

void gflux_exec_image_restore_file(unsigned long start, unsigned long length)
{
	struct mm_struct *mm = current->mm;
	struct vm_area_struct *vma;
	unsigned long cursor = start, end = start + length;

	lockdep_assert_held(&mm->context.rewrite_mutex);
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
		/* Source refaults must use the original filesystem, not shmem. The
		 * admitted source has no per-VMA private data or ->open lifecycle.
		 */
		vma->vm_ops = image->source_vm_ops;
		vma_interval_tree_insert(vma, &image->source->f_mapping->i_mmap);
		i_mmap_unlock_write(image->source->f_mapping);
		fput(old);
	}
	mmap_write_unlock(mm);
}
