// SPDX-License-Identifier: GPL-2.0
/* Instance RAM is a shmem object. File references, not long term page
 * pins, keep it alive while Linux manages faults and reverse mappings.
 */
#include <linux/file.h>
#include <linux/mm.h>
#include <linux/mman.h>
#include <linux/shmem_fs.h>
#include <gflux/linux/layout.h>
#include "aspace.h"
#include "entry/pks.h"

int gflux_register_ram(struct gflux_mm_ctx *ctx, unsigned long bytes)
{
	struct mm_struct *mm = ctx->control_mm;
	struct vm_area_struct *vma;
	unsigned long start = GFLUX_PHYS_BASE;
	int ret = -EINVAL;

	if (!bytes || !PAGE_ALIGNED(bytes) || bytes > GFLUX_IMAGE_BASE - start)
		return ret;

	mmap_read_lock(mm);
	vma = vma_lookup(mm, start);
	if (!vma || vma->vm_start != start || vma->vm_end - start != bytes ||
	    vma->vm_pgoff || !vma->vm_file || !shmem_file(vma->vm_file) ||
	    (vma->vm_flags & (VM_READ | VM_WRITE | VM_SHARED | VM_EXEC)) !=
	    (VM_READ | VM_WRITE | VM_SHARED) ||
	    i_size_read(file_inode(vma->vm_file)) < bytes)
		goto out;

	/* Claim the size once. CREATE acquires the file pointer, so it
	 * cannot see a partially initialized registration.
	 */
	if (cmpxchg(&ctx->bytes, 0, bytes)) {
		ret = -EBUSY;
		goto out;
	}
	smp_store_release(&ctx->ram, get_file(vma->vm_file));
	ret = 0;
out:
	mmap_read_unlock(mm);
	return ret;
}

/* Only unpublished windows may have their VMA protection installed.
 * Linux owns the leaves and creates them on first access.
 */
int gflux_map_supervisor(struct file *file, unsigned long va, unsigned long len,
			 unsigned long offset, unsigned long prot, bool shared)
{
	struct mm_struct *mm = current->mm;
	struct vm_area_struct *vma;
	unsigned long addr, flags;
	bool live = va >= GFLUX_VMALLOC_START && va < GFLUX_VMALLOC_END;
	int ret = -EINVAL;

	/* A running application must never observe a temporary U mapping
	 * while another vCPU is installing a new supervisor vmalloc alias.
	 */
	addr = vm_mmap(file, va, len, live ? PROT_NONE : prot,
		       (shared ? MAP_SHARED : MAP_PRIVATE) | MAP_FIXED_NOREPLACE, offset);
	if (IS_ERR_VALUE(addr))
		return (int)addr;
	mmap_write_lock(mm);
	vma = vma_lookup(mm, addr);
	if (!vma || addr != va || vma->vm_start != va || vma->vm_end - va != len ||
	    vma->vm_file != file)
		goto out;
	vm_flags_set(vma, VM_DONTDUMP | VM_DONTEXPAND | VM_NOHUGEPAGE);
	if (!(prot & PROT_EXEC))
		vm_flags_clear(vma, VM_MAYEXEC);
	if (!(prot & PROT_WRITE))
		vm_flags_clear(vma, VM_MAYWRITE);
	if (live) {
		vm_flags_set(vma, VM_READ | (prot & PROT_WRITE ? VM_WRITE : 0) |
				   (prot & PROT_EXEC ? VM_EXEC : 0));
		flags = pgprot_val(vm_get_page_prot(vma->vm_flags));
	} else {
		flags = pgprot_val(vma->vm_page_prot);
	}
	flags &= ~(_PAGE_USER | _PAGE_GLOBAL | _PAGE_PKEY_MASK);
	WRITE_ONCE(vma->vm_page_prot, __pgprot(flags | GFLUX_KEY_GUEST));
	ret = 0;
out:
	mmap_write_unlock(mm);
	if (ret)
		vm_munmap(addr, len);
	return ret;
}

int gflux_map_ram(struct gflux_mm_ctx *ctx)
{
	return gflux_map_supervisor(ctx->ram, GFLUX_PHYS_BASE, ctx->bytes, 0,
				    PROT_READ | PROT_WRITE, true);
}

/* Guest MM selects the RAM offsets and supplies COW semantics. Linux
 * owns the VMAs, page tables, dirty bits and cross-CPU TLB invalidation.
 */
static int change_mapping(struct gflux_mm_ctx *ctx, unsigned int cmd,
			  const struct gflux_detach_mapping *map)
{
	unsigned long address = map->address, length = map->length, result;

	if (!PAGE_ALIGNED(address | length | map->offset) || !length ||
	    address < PAGE_SIZE || address >= GFLUX_PHYS_BASE ||
	    length > GFLUX_PHYS_BASE - address ||
	    (address < GFLUX_VMALLOC_END && address + length > GFLUX_VMALLOC_START))
		return -EINVAL;
	if (cmd == GFLUX_DETACH_ASPACE_UNMAP) {
		if (map->prot || map->offset)
			return -EINVAL;
		return vm_munmap(address, length);
	}
	if (map->offset >= ctx->bytes || length > ctx->bytes - map->offset ||
	    (map->prot != PROT_READ && map->prot != (PROT_READ | PROT_WRITE) &&
	     map->prot != (PROT_READ | PROT_EXEC)))
		return -EINVAL;
	result = vm_mmap(ctx->ram, address, length, map->prot,
			 MAP_SHARED | MAP_FIXED_NOREPLACE, map->offset);
	return IS_ERR_VALUE(result) ? (long)result : 0;
}

int gflux_aspace_map(struct gflux_mm_ctx *ctx, unsigned int cmd,
		      const struct gflux_detach_mapping *map)
{
	struct gflux_aspace *aspace = gflux_aspace_get(ctx, map->key);
	struct gflux_attachment a = {};
	int ret;

	if (!aspace)
		return -ENOENT;
	gflux_mm_attach(&a, aspace->mm);
	ret = change_mapping(ctx, cmd, map);
	gflux_mm_detach(&a);
	gflux_aspace_put(aspace);
	return ret;
}
