// SPDX-License-Identifier: GPL-2.0
/* The guest resolves COW and supplies RAM offsets. Linux owns every
 * execution VMA and all page-table accounting and TLB invalidations.
 */
#include <linux/mm.h>
#include <linux/mman.h>
#include <linux/slab.h>
#include <gflux/linux/layout.h>
#include "aspace.h"
#include "vcpu.h"

/* Record only the actual mappings removed by a range revoke. Explicit
 * dynamic debug selection keeps the VMA walk off the regular path.
 */
#ifdef CONFIG_DYNAMIC_DEBUG
static void describe_revoke(struct _ddebug *desc, struct gflux_aspace *aspace,
			    unsigned long addr, unsigned long end)
{
	struct vm_area_struct *vma;
	VMA_ITERATOR(iter, current->mm, addr);

	mmap_read_lock(current->mm);
	for_each_vma_range(iter, vma, end) {
		for (addr = max(addr, vma->vm_start); addr < min(end, vma->vm_end);
		     addr += PAGE_SIZE)
			__dynamic_pr_debug(desc, desc->format, addr, !!(vma->vm_flags & VM_EXEC),
					   !!(vma->vm_flags & VM_WRITE), aspace->key);
	}
	mmap_read_unlock(current->mm);
}
#endif

static int apply(struct gflux_aspace *aspace, const struct gflux_pte_op *op)
{
	struct gflux_mm_ctx *ctx = aspace->ctx;
	unsigned long addr = op->va, length, offset, result, retained = 0;
	unsigned int flags;
	int ret = 0;

	lockdep_assert_held(&aspace->mappings);
	if (!PAGE_ALIGNED(addr) || addr < PAGE_SIZE || addr >= GFLUX_PHYS_BASE ||
	    !op->nr || op->nr > (GFLUX_PHYS_BASE - addr) >> PAGE_SHIFT)
		return -EINVAL;
	length = op->nr << PAGE_SHIFT;
	if (addr < GFLUX_VMALLOC_END && addr + length > GFLUX_VMALLOC_START)
		return -EINVAL;
	if (op->kind == GFLUX_PTE_OP_REVOKE) {
#ifdef CONFIG_DYNAMIC_DEBUG
		_dynamic_func_call("aspace revoke: va=%#lx exec=%u write=%u key=%u\n",
				   describe_revoke, aspace, addr, addr + length);
#endif
		aspace->watermark = max(aspace->watermark, op->epoch);
		return vm_munmap(addr, length);
	}
	offset = op->hva - GFLUX_PHYS_BASE;
	if (op->kind != GFLUX_PTE_OP_MODIFY || op->nr > PTRS_PER_PTE ||
	    !PAGE_ALIGNED(offset) || offset >= ctx->bytes || length > ctx->bytes - offset ||
	    (op->prot != PROT_READ && op->prot != (PROT_READ | PROT_WRITE) &&
	     op->prot != (PROT_READ | PROT_EXEC)))
		return -EINVAL;
	if (aspace->sealed || op->epoch < aspace->watermark) {
		pr_debug("aspace publish retry: va=%#lx key=%u\n", addr, aspace->key);
		return -EAGAIN;
	}

	/* The guest publishes a replacement only after revocation. A clean
	 * page may be published again for the first write. Complete the
	 * fault that caused the request before retrying the instruction.
	 */
	if (op->nr > 1) {
		struct vm_area_struct *vma;

		/* A retry of a compound guest mapping can already have a
		 * committed prefix. Keep its translations and hardware bits.
		 */
		mmap_read_lock(current->mm);
		vma = vma_lookup(current->mm, addr);
		if (vma && vma->vm_file == ctx->ram &&
		    (vma->vm_flags & (VM_READ | VM_WRITE | VM_EXEC)) == op->prot &&
		    (vma->vm_pgoff << PAGE_SHIFT) + addr - vma->vm_start == offset)
			retained = min(length, vma->vm_end - addr);
		mmap_read_unlock(current->mm);
	}
	if (retained < length) {
		result = vm_mmap(ctx->ram, addr + retained, length - retained, op->prot,
				 MAP_SHARED | MAP_FIXED, offset + retained);
		if (IS_ERR_VALUE(result))
			return result;
	}
	flags = op->prot & PROT_WRITE ? FAULT_FLAG_WRITE : 0;
	mmap_read_lock(current->mm);
	while (length) {
		bool unlocked = false;

		ret = fixup_user_fault(current->mm, addr, flags, &unlocked);
		if (ret)
			break;
		if (addr >= op->va + retained)
			pr_debug("aspace publish: va=%#lx exec=%u write=%u key=%u\n", addr,
				 !!(op->prot & PROT_EXEC), !!(op->prot & PROT_WRITE), aspace->key);
		length -= PAGE_SIZE;
		addr += PAGE_SIZE;
	}
	mmap_read_unlock(current->mm);
	return ret;
}

int gflux_pte_batch(struct gflux_mm_ctx *ctx, unsigned long arg)
{
	struct gflux_pte_op ops[GFLUX_PTE_MAX_ENTRIES];
	struct gflux_pte_batch batch;
	struct gflux_attachment a = {};
	struct gflux_aspace *aspace;
	unsigned int i;
	int ret = 0;

	if (copy_from_user(&batch, (void __user *)arg, sizeof(batch)))
		return -EFAULT;
	if (batch.count > ARRAY_SIZE(ops))
		return -EINVAL;
	if (batch.count && copy_from_user(ops, u64_to_user_ptr(batch.ops),
					  batch.count * sizeof(*ops)))
		return -EFAULT;
	aspace = gflux_aspace_get(ctx, batch.aspace_id);
	if (!aspace)
		return -ENOENT;
	mutex_lock(&aspace->mappings);
	gflux_mm_attach(&a, aspace->mm);
	if (!batch.count) {
		aspace->sealed = true;
		ret = vm_munmap(PAGE_SIZE, GFLUX_VMALLOC_START - PAGE_SIZE);
		if (!ret)
			ret = vm_munmap(GFLUX_VMALLOC_END, GFLUX_PHYS_BASE - GFLUX_VMALLOC_END);
	}
	for (i = 0; i < batch.count; i++) {
		ops[i].status = apply(aspace, &ops[i]);
		if (ops[i].status && ops[i].kind != GFLUX_PTE_OP_MODIFY) {
			ret = ops[i].status;
			break;
		}
	}
	gflux_mm_detach(&a);
	mutex_unlock(&aspace->mappings);
	gflux_aspace_put(aspace);
	if (!ret && batch.count && copy_to_user(u64_to_user_ptr(batch.ops), ops,
						batch.count * sizeof(*ops)))
		ret = -EFAULT;
	return ret;
}

/* Only the registered host thread consumes this CPU's publication batch. */
int gflux_publish(struct gflux_vcpu *vcpu)
{
	struct gflux_run_publish *run = &vcpu->state->publish;
	struct gflux_aspace *aspace = vcpu->aspace;
	u32 i, retry = 0, count = READ_ONCE(run->count);

	if (count > ARRAY_SIZE(run->entries) || run->aspace_id != aspace->key)
		return -EINVAL;
	if (!count)
		return 0;
	mutex_lock(&aspace->mappings);
	for (i = 0; i < count; i++) {
		struct gflux_pte_op op = run->entries[i];

		if (op.kind != GFLUX_PTE_OP_MODIFY || op.nr > GFLUX_RUN_PUBLISH_MAX_PAGES ||
		    apply(aspace, &op))
			retry |= BIT(i);
	}
	mutex_unlock(&aspace->mappings);
	run->retry = retry;
	run->count = 0;
	return 0;
}
