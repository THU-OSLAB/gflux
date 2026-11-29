// SPDX-License-Identifier: GPL-2.0
#define pr_fmt(fmt) "gflux_mm: " fmt

#include <linux/mm.h>
#include <linux/mman.h>
#include <linux/file.h>
#include <linux/pagemap.h>
#include <linux/slab.h>
#include <linux/nospec.h>
#include "aspace.h"
#include "../mm.h"
#include "../switcher.h"
#include "../symbols.h"
#include <gflux/linux/layout.h>

#define GFLUX_ASPACE_CHUNK 32

struct gflux_aspace_leaf {
	struct rb_node node;
	struct list_head retired;
	struct page *page;
	pte_t *ptep;
	unsigned long va;
	unsigned int prot;
};

/* One level per physical table; four-level paging folds P4D. */
static unsigned int shadow_levels(void)
{
	return pgtable_l5_enabled() ? 4 : 3;
}

static unsigned long *shadow_child(unsigned long entry)
{
	return __va(__sme_clr(entry & PTE_PFN_MASK));
}

static pte_t *shadow_ptep(struct gflux_aspace *aspace, unsigned long va,
			  struct gflux_shadow_reserve *reserve)
{
	unsigned long *table = (unsigned long *)aspace->root;
	unsigned int level = shadow_levels();

	while (level) {
		unsigned int shift = PAGE_SHIFT + level * 9;
		unsigned long *slot = &table[(va >> shift) & (PTRS_PER_PTE - 1)];
		unsigned long entry = READ_ONCE(*slot);

		if (!entry) {
			if (!reserve->nr)
				return NULL;
			table = reserve->pages[--reserve->nr];
			smp_store_release(slot, __pa(table) | _PAGE_TABLE);
		} else {
			table = shadow_child(entry);
		}
		level--;
	}
	return (pte_t *)&table[pte_index(va)];
}

static void shadow_free(unsigned long *table, unsigned int level, unsigned int nr)
{
	unsigned int i;

	if (level) {
		for (i = 0; i < nr; i++) {
			if (table[i])
				shadow_free(shadow_child(table[i]), level - 1, PTRS_PER_PTE);
		}
	}
	free_page((unsigned long)table);
}

static void shadow_reserve_fill(struct gflux_shadow_reserve *reserve, unsigned int nr)
{
	while (reserve->nr < nr) {
		unsigned long page = get_zeroed_page(GFP_KERNEL);

		if (!page)
			break;
		reserve->pages[reserve->nr++] = (void *)page;
	}
}

void gflux_publish_reserve_fill(struct gflux_publish_reserve *reserve)
{
	shadow_reserve_fill(&reserve->shadow, ARRAY_SIZE(reserve->shadow.pages));
	while (reserve->nr < ARRAY_SIZE(reserve->leaves)) {
		struct gflux_aspace_leaf *leaf = kmalloc(sizeof(*leaf), GFP_KERNEL);

		if (!leaf)
			break;
		reserve->leaves[reserve->nr++] = leaf;
	}
}

void gflux_publish_reserve_free(struct gflux_publish_reserve *reserve)
{
	while (reserve->shadow.nr)
		free_page((unsigned long)reserve->shadow.pages[--reserve->shadow.nr]);
	while (reserve->nr)
		kfree(reserve->leaves[--reserve->nr]);
}

static struct gflux_aspace *aspace_alloc(void)
{
	struct gflux_aspace *aspace;

	aspace = kzalloc(sizeof(*aspace), GFP_KERNEL);
	if (!aspace)
		return ERR_PTR(-ENOMEM);
	aspace->root = (pgd_t *)get_zeroed_page(GFP_KERNEL);
	if (!aspace->root) {
		kfree(aspace);
		return ERR_PTR(-ENOMEM);
	}

	/* Like pgd_alloc(), share the host kernel's tables. The x86-64 kernel
	 * preallocates the vmalloc top-level slots at boot; changes below them
	 * are visible through both roots. Host memory hot-add into an unused
	 * kernel PGD slot is outside the supported host configuration.
	 */
	clone_pgd_range(aspace->root + PTRS_PER_PGD / 2,
			gflux_kernel_pgd + PTRS_PER_PGD / 2, PTRS_PER_PGD / 2);
	kref_init(&aspace->refs);
	spin_lock_init(&aspace->lock);
	aspace->leaves = RB_ROOT;
	return aspace;
}

/* The RAM slots stay immutable once ram_end is published. They identify
 * the file and offset consumed by the lockless RUN path, not host runtime VMAs.
 */
int gflux_register_ram(struct gflux_mm_ctx *ctx, unsigned long size)
{
	struct mm_struct *mm = ctx->mm;
	unsigned long addr = GFLUX_PHYS_BASE, end;
	const vm_flags_t required = VM_READ | VM_WRITE | VM_SHARED;
	int ret = 0;

	if (!size || !PAGE_ALIGNED(size) || size > TASK_SIZE - addr)
		return -EINVAL;
	end = addr + size;
	mutex_lock(&ctx->lock);
	if (ctx->ram_end) {
		ret = -EBUSY;
		goto out;
	}
	mmap_read_lock(mm);
	while (addr < end) {
		struct vm_area_struct *vma = vma_lookup(mm, addr);
		struct gflux_ram_slot *slot;

		if (!vma || !vma->vm_file || (vma->vm_flags & required) != required) {
			ret = -EINVAL;
			break;
		}
		slot = kmalloc(sizeof(*slot), GFP_KERNEL);
		if (!slot) {
			ret = -ENOMEM;
			break;
		}
		slot->start = addr;
		slot->end = min(vma->vm_end, end);
		slot->pgoff = vma->vm_pgoff + ((addr - vma->vm_start) >> PAGE_SHIFT);
		slot->file = get_file(vma->vm_file);
		list_add_tail(&slot->node, &ctx->ram_slots);
		addr = slot->end;
	}
	mmap_read_unlock(mm);
	if (!ret)
		smp_store_release(&ctx->ram_end, end);
	else
		gflux_ram_slots_clear(ctx);
out:
	mutex_unlock(&ctx->lock);
	return ret;
}

int gflux_aspace_create(struct gflux_mm_ctx *ctx)
{
	struct gflux_aspace *aspace = aspace_alloc();
	int ret;

	if (IS_ERR(aspace))
		return PTR_ERR(aspace);
	/* Reserve an ID before publishing the initialized root. */
	ret = xa_alloc_cyclic(&ctx->aspaces, &aspace->key, NULL,
			      XA_LIMIT(1, INT_MAX), &ctx->next_aspace_id, GFP_KERNEL);
	if (ret < 0)
		goto put;
	ret = xa_err(xa_store(&ctx->aspaces, aspace->key, aspace, GFP_KERNEL));
	if (!ret) {
		pr_debug("created aspace: key=%u\n", aspace->key);
		return aspace->key;
	}
	xa_erase(&ctx->aspaces, aspace->key);
put:
	gflux_aspace_put(aspace);
	return ret;
}

struct gflux_aspace *gflux_aspace_get(struct gflux_mm_ctx *ctx, u32 id)
{
	struct gflux_aspace *aspace;

	xa_lock(&ctx->aspaces);
	aspace = xa_load(&ctx->aspaces, id);
	if (aspace)
		kref_get(&aspace->refs);
	xa_unlock(&ctx->aspaces);
	return aspace;
}

static bool aspace_stale(const struct gflux_aspace *aspace, u64 epoch)
{
	lockdep_assert_held(&aspace->lock);
	return aspace->sealed || epoch < aspace->watermark;
}

static int aspace_install_leaf(struct gflux_aspace *aspace,
			       struct gflux_aspace_leaf **prepared)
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
	pte = pfn_pte(page_to_pfn(leaf->page),
		      (prot & PROT_WRITE) ? PAGE_SHARED :
		     ((prot & PROT_EXEC) ? PAGE_READONLY_EXEC : PAGE_READONLY));
	/* Hardware can only retain the old, more restrictive permissions for
	 * an upgrade. x86 invalidates the faulting translation on #PF.
	 */
	native_set_pte(leaf->ptep, pte);
	pr_debug("aspace publish: va=%#lx exec=%u write=%u key=%u\n", leaf->va,
		 !!(prot & PROT_EXEC), !!(prot & PROT_WRITE), aspace->key);
	return 0;
}

static int aspace_commit(struct gflux_aspace *aspace, unsigned long va,
			 struct gflux_aspace_leaf **leaves, unsigned int nr,
			 struct gflux_shadow_reserve *reserve, u64 epoch)
{
	unsigned int i;
	int ret = 0;

	lockdep_assert_held(&aspace->lock);
	if (aspace_stale(aspace, epoch)) {
		pr_debug("aspace publish retry: va=%#lx key=%u\n", va, aspace->key);
		return -EAGAIN;
	}

	/* Link zeroed tables first. A shortage can leave empty tables linked,
	 * but cannot publish any part of the entry.
	 */
	for (i = 0; i < nr; i++) {
		leaves[i]->ptep = shadow_ptep(aspace, leaves[i]->va, reserve);
		if (!leaves[i]->ptep)
			return -ENOMEM;
	}
	for (i = 0; i < nr && !ret; i++)
		ret = aspace_install_leaf(aspace, &leaves[i]);
	return ret;
}

static int aspace_publish_chunk(struct gflux_mm_ctx *ctx, struct gflux_aspace *aspace,
				unsigned long va, unsigned long hva, unsigned int nr,
				unsigned int prot, u64 epoch, struct gflux_shadow_reserve *reserve)
{
	struct gflux_aspace_leaf *leaves[GFLUX_ASPACE_CHUNK] = {};
	struct page *pages[GFLUX_ASPACE_CHUNK];
	struct mm_struct *ram_mm = ctx->mm;
	unsigned int i, tables = shadow_levels();
	long got;
	int locked = 1, ret = 0;

	if (pmd_index(va) != pmd_index(va + (nr - 1) * PAGE_SIZE))
		tables *= 2;
	shadow_reserve_fill(reserve, tables);
	mmap_read_lock(ram_mm);
	got = get_user_pages_remote(ram_mm, hva, nr,
				    (prot & PROT_WRITE) ? FOLL_WRITE : 0, pages, &locked);
	if (locked)
		mmap_read_unlock(ram_mm);
	if (got != nr) {
		if (got > 0)
			release_pages(pages, got);
		return got < 0 ? got : -EFAULT;
	}
	for (i = 0; i < nr; i++) {
		leaves[i] = kmalloc(sizeof(*leaves[i]), GFP_KERNEL);
		if (!leaves[i]) {
			ret = -ENOMEM;
			goto out;
		}
		*leaves[i] = (struct gflux_aspace_leaf) {
			.page = pages[i],
			.va = va + i * PAGE_SIZE,
			.prot = prot,
		};
	}

	spin_lock(&aspace->lock);
	ret = aspace_commit(aspace, va, leaves, nr, reserve, epoch);
	spin_unlock(&aspace->lock);
	for (i = 0; i < nr; i++) {
		if (leaves[i]) {
			put_page(pages[i]);
			kfree(leaves[i]);
		}
	}
	return ret;
 out:
	for (i = 0; i < nr; i++)
		kfree(leaves[i]);
	release_pages(pages, nr);
	return ret;
}

static bool aspace_range_valid(unsigned long va, unsigned long nr)
{
	return va >= PAGE_SIZE && va < GFLUX_PHYS_BASE && PAGE_ALIGNED(va) &&
	       nr && nr <= (GFLUX_PHYS_BASE - va) >> PAGE_SHIFT;
}

static bool aspace_publish_valid(const struct gflux_pte_publish_entry *e,
				 unsigned long ram_end)
{
	return aspace_range_valid(e->va, e->nr) && e->nr <= PTRS_PER_PTE &&
	       (e->prot == PROT_READ || e->prot == (PROT_READ | PROT_WRITE) ||
		e->prot == (PROT_READ | PROT_EXEC)) &&
	       e->hva >= GFLUX_PHYS_BASE && e->hva < ram_end &&
	       PAGE_ALIGNED(e->hva) && e->nr <= (ram_end - e->hva) >> PAGE_SHIFT;
}

int gflux_pte_publish(struct gflux_mm_ctx *ctx, unsigned long arg)
{
	struct gflux_pte_publish_entry entries[GFLUX_PTE_MAX_ENTRIES];
	unsigned long ram_end = smp_load_acquire(&ctx->ram_end);
	struct gflux_shadow_reserve reserve = {};
	struct gflux_pte_batch batch;
	struct gflux_aspace *aspace;
	struct gflux_thread *thread;
	unsigned int i;
	int ret = 0;

	if (copy_from_user(&batch, (void __user *)arg, sizeof(batch)))
		return -EFAULT;
	if (!batch.count || batch.count > ARRAY_SIZE(entries) || !ram_end)
		return -EINVAL;
	if (copy_from_user(entries, u64_to_user_ptr(batch.entries),
			   batch.count * sizeof(entries[0])))
		return -EFAULT;
	for (i = 0; i < batch.count; i++) {
		if (!aspace_publish_valid(&entries[i], ram_end))
			return -EINVAL;
	}
	aspace = gflux_aspace_get(ctx, batch.aspace_id);
	if (!aspace)
		return -ENOENT;
	thread = gflux_current_thread(ctx);
	if (thread)
		gflux_publish_reserve_fill(&thread->reserve);
	for (i = 0; i < batch.count && !ret; i++) {
		const struct gflux_pte_publish_entry *e = &entries[i];
		unsigned int skip = 0;

		while (skip < e->nr && !ret) {
			unsigned int nr = min_t(unsigned int, e->nr - skip, GFLUX_ASPACE_CHUNK);
			unsigned long offset = (unsigned long)skip << PAGE_SHIFT;

			ret = aspace_publish_chunk(ctx, aspace, e->va + offset,
						  e->hva + offset, nr, e->prot,
						  batch.epoch, &reserve);
			skip += nr;
		}
	}
	while (reserve.nr)
		free_page((unsigned long)reserve.pages[--reserve.nr]);
	gflux_aspace_put(aspace);
	return ret;
}

/* Each newly installed leaf takes the fast-only GUP reference. The page
 * stays referenced until the last translation has acknowledged revocation.
 */
static bool aspace_publish_fast(struct gflux_mm_ctx *ctx, struct gflux_aspace *aspace,
				struct gflux_publish_reserve *reserve,
				const struct gflux_pte_publish_entry *e, u64 epoch)
{
	struct gflux_aspace_leaf *leaves[GFLUX_RUN_PUBLISH_MAX_PAGES];
	struct page *pages[GFLUX_RUN_PUBLISH_MAX_PAGES];
	struct gflux_ram_slot *slot;
	struct address_space *mapping = NULL;
	unsigned int i;
	pgoff_t index;
	int got, ret = -EAGAIN;

	if (e->nr > reserve->nr)
		return false;
	list_for_each_entry(slot, &ctx->ram_slots, node) {
		if (e->hva >= slot->start && e->hva < slot->end &&
		    e->nr <= (slot->end - e->hva) >> PAGE_SHIFT) {
			mapping = slot->file->f_mapping;
			index = slot->pgoff + ((e->hva - slot->start) >> PAGE_SHIFT);
			break;
		}
	}
	if (!mapping)
		return false;
	got = get_user_pages_fast_only(e->hva, e->nr,
				      (e->prot & PROT_WRITE) ? FOLL_WRITE : 0, pages);
	if (got != e->nr)
		goto out_pages;
	for (i = 0; i < e->nr; i++) {
		struct folio *folio = page_folio(pages[i]);

		if (folio_mapping(folio) != mapping ||
		    folio->index + folio_page_idx(folio, pages[i]) != index + i)
			goto out_pages;
		leaves[i] = reserve->leaves[reserve->nr - e->nr + i];
		*leaves[i] = (struct gflux_aspace_leaf) {
			.page = pages[i],
			.va = e->va + i * PAGE_SIZE,
			.prot = e->prot,
		};
	}
	if (!spin_trylock(&aspace->lock))
		goto out_pages;
	ret = aspace_commit(aspace, e->va, leaves, e->nr, &reserve->shadow, epoch);
	spin_unlock(&aspace->lock);
	reserve->nr -= e->nr;
	for (i = 0; i < e->nr; i++) {
		if (leaves[i]) {
			reserve->leaves[reserve->nr++] = leaves[i];
			put_page(pages[i]);
		}
	}
	return !ret;

out_pages:
	while (got > 0)
		put_page(pages[--got]);
	return false;
}

void gflux_pte_publish_run(struct gflux_mm_ctx *ctx, struct gflux_aspace *aspace,
			   struct gflux_publish_reserve *reserve,
			   struct gflux_run_publish *shared, u32 count)
{
	struct gflux_pte_publish_entry entries[GFLUX_PTE_MAX_ENTRIES];
	unsigned long ram_end = smp_load_acquire(&ctx->ram_end);
	u32 key = READ_ONCE(shared->aspace_id), retry = 0;
	u64 epoch = READ_ONCE(shared->epoch);
	unsigned int i;

	if (count > ARRAY_SIZE(entries) || key != aspace->key || !ram_end) {
		retry = U32_MAX;
		goto ack;
	}
	count = array_index_nospec(count - 1, ARRAY_SIZE(entries)) + 1;
	memcpy(entries, shared->entries, count * sizeof(entries[0]));
	for (i = 0; i < count; i++) {
		if (!aspace_publish_valid(&entries[i], ram_end) ||
		    !aspace_publish_fast(ctx, aspace, reserve, &entries[i], epoch))
			retry |= BIT(i);
	}
 ack:
	WRITE_ONCE(shared->retry, retry);
	WRITE_ONCE(shared->count, 0);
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
			  unsigned int count, u64 epoch)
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
				native_ptep_get_and_clear(leaf->ptep);
				rb_erase(&leaf->node, &aspace->leaves);
				list_add_tail(&leaf->retired, &retired);
				start = leaf->va + PAGE_SIZE;
				pr_debug("aspace revoke: va=%#lx exec=%u write=%u key=%u\n",
					 leaf->va, !!(leaf->prot & PROT_EXEC),
					 !!(leaf->prot & PROT_WRITE), aspace->key);
			}
			if (!node || rb_entry(node, struct gflux_aspace_leaf, node)->va >= end)
				start = end;
			spin_unlock(&aspace->lock);
		}
	}

	/* An overlapping revoke can see an empty slot while another caller
	 * still owns the old page reference. Both must acknowledge the shootdown.
	 */
	spin_lock(&aspace->lock);
	flush = aspace->retirements != 0;
	spin_unlock(&aspace->lock);
	if (flush)
		gflux_switcher_flush(aspace);
	if (!list_empty(&retired)) {
		spin_lock(&aspace->lock);
		aspace->retirements--;
		spin_unlock(&aspace->lock);
	}
	list_for_each_entry_safe(leaf, next, &retired, retired) {
		if (leaf->prot & PROT_WRITE)
			set_page_dirty_lock(leaf->page);
		put_page(leaf->page);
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
	aspace = gflux_aspace_get(ctx, batch.aspace_id);
	if (!aspace)
		return -ENOENT;
	aspace_revoke(aspace, entries, batch.count, batch.epoch);
	gflux_aspace_put(aspace);
	return 0;
}

int gflux_aspace_destroy(struct gflux_mm_ctx *ctx, unsigned long id)
{
	struct gflux_aspace *aspace;

	if (!id || id > U32_MAX)
		return -EINVAL;
	aspace = xa_erase(&ctx->aspaces, id);
	if (!aspace)
		return -ENOENT;
	aspace_revoke(aspace, NULL, 0, 0);
	gflux_aspace_put(aspace);
	return 0;
}

static void aspace_release(struct kref *ref)
{
	struct gflux_aspace *aspace = container_of(ref, struct gflux_aspace, refs);

	aspace_revoke(aspace, NULL, 0, 0);
	shadow_free((unsigned long *)aspace->root, shadow_levels(), PTRS_PER_PGD / 2);
	pr_debug("released aspace: key=%u\n", aspace->key);
	kfree(aspace);
}

void gflux_aspace_put(struct gflux_aspace *aspace)
{
	kref_put(&aspace->refs, aspace_release);
}
