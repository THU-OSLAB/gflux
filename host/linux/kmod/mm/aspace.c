// SPDX-License-Identifier: GPL-2.0
#define pr_fmt(fmt) "gflux_mm: " fmt

#include <linux/mman.h>
#include "aspace.h"
#include "lifecycle.h"

#define GFLUX_ASPACE_CHUNK 32

struct gflux_aspace_leaf {
	struct rb_node node;
	struct list_head retired;
	struct page *page;
	pte_t *ptep;
	unsigned long va;
	unsigned int prot;
};

static vm_fault_t aspace_missing(const struct vm_special_mapping *sm,
				 struct vm_area_struct *vma, struct vm_fault *vmf)
{
	return VM_FAULT_SIGBUS;
}

static const struct vm_special_mapping aspace_mapping = {
	.name = "[gflux-application]",
	.fault = aspace_missing,
};

struct gflux_aspace *gflux_aspace_alloc(void)
{
	struct gflux_aspace *aspace;
	struct vm_area_struct *vma;

	aspace = kzalloc(sizeof(*aspace), GFP_KERNEL);
	if (!aspace)
		return ERR_PTR(-ENOMEM);
	aspace->root = gflux_alloc_mm();
	if (!aspace->root) {
		kfree(aspace);
		return ERR_PTR(-ENOMEM);
	}

	/* The root is never a host task's mm. Its one VMA and all allocated
	 * page tables stay in place until the last proc or ioctl reference drops.
	 */
	mmap_write_lock(aspace->root);
	vma = gflux_install_special_mapping(aspace->root, 0, GFLUX_PHYS_BASE,
					   VM_PFNMAP | VM_DONTCOPY | VM_DONTDUMP,
					   &aspace_mapping);
	mmap_write_unlock(aspace->root);
	if (IS_ERR(vma)) {
		mmput(aspace->root);
		kfree(aspace);
		return ERR_CAST(vma);
	}
	kref_init(&aspace->refs);
	spin_lock_init(&aspace->lock);
	aspace->leaves = RB_ROOT;
	return aspace;
}

/* The direct map belongs to proc0 and stays mapped for the context lifetime. */
int gflux_register_ram(struct gflux_mm_ctx *ctx, unsigned long size)
{
	struct mm_struct *mm = ctx->proc0.mm;
	unsigned long addr = GFLUX_PHYS_BASE;
	const vm_flags_t required = VM_READ | VM_WRITE | VM_SHARED;
	int ret = 0;

	if (current->mm != mm || !size || !PAGE_ALIGNED(size) ||
	    size > TASK_SIZE - GFLUX_PHYS_BASE)
		return -EINVAL;
	mutex_lock(&ctx->lock);
	if (ctx->ram_end) {
		ret = -EBUSY;
		goto out;
	}
	mmap_read_lock(mm);
	while (addr < GFLUX_PHYS_BASE + size) {
		struct vm_area_struct *vma = vma_lookup(mm, addr);

		if (!vma || (vma->vm_flags & required) != required) {
			ret = -EINVAL;
			break;
		}
		addr = vma->vm_end;
	}
	mmap_read_unlock(mm);
	if (!ret)
		smp_store_release(&ctx->ram_end, GFLUX_PHYS_BASE + size);
out:
	mutex_unlock(&ctx->lock);
	return ret;
}

static struct gflux_aspace *aspace_lookup(struct gflux_mm_ctx *ctx, u32 key)
{
	struct gflux_proc *proc;
	struct gflux_aspace *aspace;

	if (!key)
		return ERR_PTR(-EINVAL);
	proc = gflux_proc_get_by_key(ctx, key);
	if (!proc)
		return ERR_PTR(-ENOENT);
	aspace = proc->aspace;
	kref_get(&aspace->refs);
	gflux_proc_put(ctx, key, proc);
	return aspace;
}

static bool aspace_stale(const struct gflux_aspace *aspace, u64 epoch)
{
	lockdep_assert_held(&aspace->lock);
	return aspace->sealed || epoch < aspace->watermark;
}

static int aspace_record_ptep(pte_t *ptep, unsigned long va, void *data)
{
	struct gflux_aspace_leaf **leaves = data;
	struct gflux_aspace_leaf *leaf = leaves[(va - leaves[0]->va) >> PAGE_SHIFT];

	/* On x86-64 the PTE pointer is stable until root teardown. */
	leaf->ptep = ptep;
	return 0;
}

static int aspace_install_leaf(struct gflux_aspace *aspace,
			       struct gflux_aspace_leaf **prepared, u32 key)
{
	struct gflux_aspace_leaf *leaf = *prepared;
	struct rb_node **link = &aspace->leaves.rb_node, *parent = NULL;
	unsigned int prot = leaf->prot;
	pte_t pte;

	lockdep_assert_held(&aspace->lock);
	while (*link) {
		struct gflux_aspace_leaf *old;

		parent = *link;
		old = rb_entry(parent, struct gflux_aspace_leaf, node);
		if (leaf->va < old->va) {
			link = &parent->rb_left;
		} else if (leaf->va > old->va) {
			link = &parent->rb_right;
		} else {
			/* Replacement or reduction requires a separate revoke. */
			if (leaf->page != old->page || (old->prot & ~prot))
				return -EAGAIN;
			if (old->prot == prot)
				return 0;
			old->prot = prot;
			leaf = old;
			goto install;
		}
	}
	rb_link_node(&leaf->node, parent, link);
	rb_insert_color(&leaf->node, &aspace->leaves);
	*prepared = NULL;
install:
	pte = pte_mkspecial(pfn_pte(page_to_pfn(leaf->page),
			gflux_arch_alias_prot(prot & PROT_WRITE, prot & PROT_EXEC)));
	/* Hardware can only retain the old, more restrictive permissions for
	 * an upgrade. x86 invalidates the faulting translation on #PF.
	 */
	set_pte_at(aspace->root, leaf->va, leaf->ptep, pte);
	pr_debug("aspace publish: va=%#lx exec=%u write=%u key=%u\n", leaf->va,
		 !!(prot & PROT_EXEC), !!(prot & PROT_WRITE), key);
	return 0;
}

static int aspace_publish_chunk(struct gflux_mm_ctx *ctx, struct gflux_aspace *aspace,
				unsigned long va, unsigned long hva, unsigned int nr,
				unsigned int prot, u64 epoch, u32 key)
{
	struct gflux_aspace_leaf *leaves[GFLUX_ASPACE_CHUNK] = {};
	struct page *pages[GFLUX_ASPACE_CHUNK];
	struct mm_struct *ram_mm = ctx->proc0.mm;
	unsigned int i;
	long pinned;
	int locked = 1, ret = 0;

	mmap_read_lock(ram_mm);
	pinned = pin_user_pages_remote(ram_mm, hva, nr, FOLL_LONGTERM |
				       ((prot & PROT_WRITE) ? FOLL_WRITE : 0), pages, &locked);
	if (locked)
		mmap_read_unlock(ram_mm);
	if (pinned != nr) {
		if (pinned > 0)
			unpin_user_pages(pages, pinned);
		return pinned < 0 ? pinned : -EFAULT;
	}
	for (i = 0; i < nr; i++) {
		leaves[i] = kmalloc(sizeof(*leaves[i]), GFP_KERNEL);
		if (!leaves[i]) {
			ret = -ENOMEM;
			goto out;
		}
		leaves[i]->page = pages[i];
		leaves[i]->va = va + i * PAGE_SIZE;
		leaves[i]->prot = prot;
	}
	ret = apply_to_page_range(aspace->root, va, nr * PAGE_SIZE,
				  aspace_record_ptep, leaves);
	if (ret)
		goto out;

	spin_lock(&aspace->lock);
	if (aspace_stale(aspace, epoch)) {
		pr_debug("aspace publish retry: va=%#lx key=%u\n", va, key);
		ret = -EAGAIN;
	} else {
		for (i = 0; i < nr && !ret; i++)
			ret = aspace_install_leaf(aspace, &leaves[i], key);
	}
	spin_unlock(&aspace->lock);
	for (i = 0; i < nr; i++) {
		if (leaves[i]) {
			unpin_user_page(pages[i]);
			kfree(leaves[i]);
		}
	}
	return ret;
out:
	for (i = 0; i < nr; i++)
		kfree(leaves[i]);
	unpin_user_pages(pages, nr);
	return ret;
}

static bool aspace_range_valid(unsigned long va, unsigned long nr)
{
	return va >= PAGE_SIZE && va < GFLUX_PHYS_BASE && PAGE_ALIGNED(va) &&
	       nr && nr <= (GFLUX_PHYS_BASE - va) >> PAGE_SHIFT;
}

int gflux_pte_publish(struct gflux_mm_ctx *ctx, unsigned long arg)
{
	struct gflux_pte_publish_entry entries[GFLUX_PTE_MAX_ENTRIES];
	unsigned long ram_end = smp_load_acquire(&ctx->ram_end);
	struct gflux_pte_batch batch;
	struct gflux_aspace *aspace;
	unsigned int i;
	int ret = 0;

	if (copy_from_user(&batch, (void __user *)arg, sizeof(batch)))
		return -EFAULT;
	if (!batch.count || batch.count > ARRAY_SIZE(entries) || !ram_end ||
	    !smp_load_acquire(&ctx->base_maps_ready))
		return -EINVAL;
	if (copy_from_user(entries, u64_to_user_ptr(batch.entries),
			   batch.count * sizeof(entries[0])))
		return -EFAULT;
	for (i = 0; i < batch.count; i++) {
		const struct gflux_pte_publish_entry *e = &entries[i];
		unsigned long end;

		if (!aspace_range_valid(e->va, e->nr) || e->nr > PTRS_PER_PTE ||
		    (e->prot != PROT_READ && e->prot != (PROT_READ | PROT_WRITE) &&
		     e->prot != (PROT_READ | PROT_EXEC)) ||
		    e->hva < GFLUX_PHYS_BASE || e->hva >= ram_end ||
		    !PAGE_ALIGNED(e->hva) || e->nr > (ram_end - e->hva) >> PAGE_SHIFT)
			return -EINVAL;
		end = e->va + ((unsigned long)e->nr << PAGE_SHIFT);
		if ((e->va < GFLUX_VMALLOC_END && end > GFLUX_VMALLOC_START) ||
		    gflux_mm_range_list_overlaps(&ctx->base_maps, e->va, end))
			return -EINVAL;
	}
	aspace = aspace_lookup(ctx, batch.proc_key);
	if (IS_ERR(aspace))
		return PTR_ERR(aspace);
	for (i = 0; i < batch.count && !ret; i++) {
		const struct gflux_pte_publish_entry *e = &entries[i];
		unsigned int skip = 0;

		while (skip < e->nr && !ret) {
			unsigned int nr = min_t(unsigned int, e->nr - skip, GFLUX_ASPACE_CHUNK);
			unsigned long offset = (unsigned long)skip << PAGE_SHIFT;

			ret = aspace_publish_chunk(ctx, aspace, e->va + offset,
						  e->hva + offset, nr, e->prot,
						  batch.epoch, batch.proc_key);
			skip += nr;
		}
	}
	gflux_aspace_put(aspace);
	return ret;
}

static struct rb_node *aspace_first(const struct gflux_aspace *aspace, unsigned long va)
{
	struct rb_node *node = aspace->leaves.rb_node, *first = NULL;

	while (node) {
		if (rb_entry(node, struct gflux_aspace_leaf, node)->va >= va) {
			first = node;
			node = node->rb_left;
		} else {
			node = node->rb_right;
		}
	}
	return first;
}

static void aspace_revoke(struct gflux_aspace *aspace,
			  const struct gflux_pte_revoke_entry *entries,
			  unsigned int count, u64 epoch, u32 key)
{
	struct gflux_aspace_leaf *leaf, *next;
	unsigned int i;
	bool flush;
	LIST_HEAD(retired);

	spin_lock(&aspace->lock);
	aspace->watermark = max(aspace->watermark, epoch);
	if (!count)
		aspace->sealed = true;
	spin_unlock(&aspace->lock);

	for (i = 0; i < max(1U, count); i++) {
		unsigned long start = count ? entries[i].va : 0;
		unsigned long end = count ? start + (entries[i].nr << PAGE_SHIFT) : GFLUX_PHYS_BASE;

		while (start < end) {
			unsigned int nr = GFLUX_ASPACE_CHUNK;
			struct rb_node *node;

			spin_lock(&aspace->lock);
			node = aspace_first(aspace, start);
			while (node && nr--) {
				leaf = rb_entry(node, struct gflux_aspace_leaf, node);
				if (leaf->va >= end)
					break;
				node = rb_next(node);
				if (list_empty(&retired))
					aspace->retirements++;
				ptep_get_and_clear(aspace->root, leaf->va, leaf->ptep);
				rb_erase(&leaf->node, &aspace->leaves);
				list_add_tail(&leaf->retired, &retired);
				start = leaf->va + PAGE_SIZE;
				pr_debug("aspace revoke: va=%#lx exec=%u write=%u key=%u\n",
					 leaf->va, !!(leaf->prot & PROT_EXEC),
					 !!(leaf->prot & PROT_WRITE), key);
			}
			if (!node || rb_entry(node, struct gflux_aspace_leaf, node)->va >= end)
				start = end;
			spin_unlock(&aspace->lock);
		}
	}

	/* An overlapping revoke can see an empty slot while another caller
	 * still owns its old pin. Both must acknowledge the shootdown.
	 */
	spin_lock(&aspace->lock);
	flush = aspace->retirements != 0;
	spin_unlock(&aspace->lock);
	if (flush)
		gflux_switcher_flush(aspace->root);
	if (!list_empty(&retired)) {
		spin_lock(&aspace->lock);
		aspace->retirements--;
		spin_unlock(&aspace->lock);
	}
	list_for_each_entry_safe(leaf, next, &retired, retired) {
		unpin_user_pages_dirty_lock(&leaf->page, 1, leaf->prot & PROT_WRITE);
		kfree(leaf);
	}
}

int gflux_pte_revoke(struct gflux_mm_ctx *ctx, unsigned long arg)
{
	struct gflux_pte_revoke_entry entries[GFLUX_PTE_MAX_ENTRIES];
	struct gflux_pte_batch batch;
	struct gflux_aspace *aspace;
	unsigned int i;

	if (copy_from_user(&batch, (void __user *)arg, sizeof(batch)))
		return -EFAULT;
	if (batch.count > ARRAY_SIZE(entries))
		return -EINVAL;
	if (batch.count && copy_from_user(entries, u64_to_user_ptr(batch.entries),
					  batch.count * sizeof(entries[0])))
		return -EFAULT;
	for (i = 0; i < batch.count; i++) {
		if (!aspace_range_valid(entries[i].va, entries[i].nr))
			return -EINVAL;
	}
	aspace = aspace_lookup(ctx, batch.proc_key);
	if (IS_ERR(aspace))
		return PTR_ERR(aspace);
	aspace_revoke(aspace, entries, batch.count, batch.epoch, batch.proc_key);
	gflux_aspace_put(aspace);
	return 0;
}

static void aspace_release(struct kref *ref)
{
	struct gflux_aspace *aspace = container_of(ref, struct gflux_aspace, refs);

	aspace_revoke(aspace, NULL, 0, 0, 0);
	mmput(aspace->root);
	kfree(aspace);
}

void gflux_aspace_put(struct gflux_aspace *aspace)
{
	kref_put(&aspace->refs, aspace_release);
}
