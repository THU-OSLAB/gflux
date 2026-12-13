// SPDX-License-Identifier: GPL-2.0
/*
 * Application roots track guest processes through publish and revoke.
 * The ring2 guest kernel has one shared address space, without a user key.
 * Its supervisor leaves translate host VAs directly and use the same
 * invalidation sequence, dirty tracking and TLB shootdown as user leaves.
 *
 * A present shadow PTE is the whole state of one translation: it maps an
 * application VA page to a host page that GUP returned for the host process,
 * with FOLL_WRITE for writable leaves, so the application never gets more than
 * the host process already has. Which pages it sees is the guest's decision,
 * within the registered guest RAM window.
 *
 * A leaf holds no page reference. It exists only while the host mapping that
 * GUP resolved exists: every host operation that removes that mapping calls
 * the mmu notifier, which clears the leaf and flushes before returning, and
 * the page stays alive until then. Clearing a leaf therefore marks the page
 * dirty without a reference.
 *
 * An application operation takes one VA stripe at a time. The stripe's
 * XArray maps a guest RAM page to the head of its alias chain. A host
 * invalidation visits every stripe, including aliases of the ZERO_PAGE.
 *
 * Only directory creation and a PKS local revoke nest root_lock inside
 * a stripe. Global revokes and sealing drop root_lock before walking.
 * The context's invalidate_lock is never nested with either lock.
 */
#define pr_fmt(fmt) "gflux_mm: " fmt

#include <linux/mem_encrypt.h>
#include <linux/mm.h>
#include <linux/mman.h>
#include <linux/nospec.h>
#include <asm/invpcid.h>
#include <linux/slab.h>
#include <linux/sched.h>
#include "aspace.h"
#include "mm.h"
#include "switcher.h"
#include <gflux/linux/layout.h>

/* Pages resolved and committed together by the publish ioctl. */
#define GFLUX_PUBLISH_CHUNK 32
/* Limit one notifier critical section even for a heavily aliased page. */
#define GFLUX_ZAP_BATCH 512

/* A prime stripe count spreads power-of-two strides across cache lines
 * and keeps the parallel root within kmalloc-512 on x86.
 */
enum { GFLUX_PTE_STRIPES = 5 };

/* Keep every PTE table, including its presence bitmap, in one stripe. */
static struct gflux_pte_stripe *pte_stripe(struct gflux_aspace *aspace, unsigned long va)
{
	unsigned int index = (va >> PMD_SHIFT) % GFLUX_PTE_STRIPES;

	return &aspace->stripes[aspace->nr_stripes == 1 ? 0 : index];
}

static unsigned int table_chunk(unsigned long va, unsigned int nr)
{
	return min_t(unsigned int, nr, PTRS_PER_PTE - pte_index(va));
}

static unsigned long ram_page(unsigned long hva)
{
	return (hva - GFLUX_PHYS_BASE) >> PAGE_SHIFT;
}

static void aspace_release(struct kref *ref);

void gflux_aspace_put(struct gflux_aspace *aspace)
{
	kref_put(&aspace->refs, aspace_release);
}

struct gflux_aspace *gflux_aspace_alloc(unsigned int nr_stripes)
{
	struct gflux_aspace *aspace = kzalloc(struct_size(aspace, stripes, nr_stripes), GFP_KERNEL);
	unsigned int i;

	if (!aspace)
		return NULL;
	aspace->root = gflux_shadow_alloc_root();
	if (!aspace->root) {
		kfree(aspace);
		return NULL;
	}
	kref_init(&aspace->refs);
	spin_lock_init(&aspace->root_lock);
	aspace->nr_stripes = nr_stripes;
	for (i = 0; i < aspace->nr_stripes; i++) {
		xa_init(&aspace->stripes[i].rmap);
		INIT_LIST_HEAD(&aspace->stripes[i].mapped_tables);
	}
	INIT_LIST_HEAD(&aspace->table_pages);
	return aspace;
}

int gflux_aspace_create(struct gflux_mm_ctx *ctx, unsigned long parent)
{
	struct gflux_aspace *aspace;
	unsigned long index = 0;
	bool parallel;
	int ret;

	if (parent)
		return -EINVAL;
	/* A second registered vCPU makes parallel publication possible.
	 * This is only a sizing hint. A single stripe is always correct.
	 */
	parallel = xa_find(&ctx->vcpus, &index, ULONG_MAX, XA_PRESENT) &&
		   xa_find_after(&ctx->vcpus, &index, ULONG_MAX, XA_PRESENT);
	aspace = gflux_aspace_alloc(parallel ? GFLUX_PTE_STRIPES : 1);
	if (!aspace)
		return -ENOMEM;
	/* One reference for the context, one held until the key is returned. */
	kref_get(&aspace->refs);
#ifdef CONFIG_RING2
	/* Entry directories are complete before the instance is published.
	 * Scheduling only updates leaves in the shared tables.
	 */
	clone_pgd_range(aspace->root + PTRS_PER_PGD / 2,
			ctx->guest->root + PTRS_PER_PGD / 2, PTRS_PER_PGD / 2);
#endif
	ret = xa_alloc_cyclic(&ctx->aspaces, &aspace->key, aspace, XA_LIMIT(1, INT_MAX),
			      &ctx->next_aspace_id, GFP_KERNEL);
	if (ret < 0) {
		gflux_aspace_put(aspace);
	} else {
		ret = aspace->key;
		pr_debug("created aspace: key=%u\n", ret);
	}
	gflux_aspace_put(aspace);
	return ret;
}

/*
 * The guest RAM window starts at GFLUX_PHYS_BASE; registration records its
 * end once. Publications must point into it.
 */
int gflux_register_ram(struct gflux_mm_ctx *ctx, unsigned long size)
{
	if (!size || !PAGE_ALIGNED(size) || size > TASK_SIZE - GFLUX_PHYS_BASE)
		return -EINVAL;
	if (IS_ENABLED(CONFIG_RING2) && size > GFLUX_IMAGE_BASE - GFLUX_PHYS_BASE)
		return -EINVAL;
	if (cmpxchg_release(&ctx->ram_end, 0, GFLUX_PHYS_BASE + size))
		return -EBUSY;
	return 0;
}

/*
 * A publication samples the sequence before GUP and commits under the leaf
 * lock only if no invalidation started or ran meanwhile: the host may have
 * removed the page from its mapping after GUP found it.
 */
u64 gflux_invalidate_snapshot(struct gflux_mm_ctx *ctx)
{
	u64 seq = READ_ONCE(ctx->invalidate_seq);

	smp_rmb();
	return seq;
}

bool gflux_invalidate_retry(struct gflux_mm_ctx *ctx, u64 seq)
{
	if (READ_ONCE(ctx->invalidate_in_progress))
		return true;
	smp_rmb();
	return READ_ONCE(ctx->invalidate_seq) != seq;
}

static int rmap_link(struct gflux_pte_stripe *stripe, struct gflux_shadow_slot *slot,
		     unsigned long ram)
{
	struct gflux_shadow_meta *meta = gflux_shadow_slot_meta(slot);
	struct gflux_shadow_slot *first = __xa_store(&stripe->rmap, ram, slot, GFP_NOWAIT);

	if (xa_is_err(first))
		return -ENOMEM;
	if (first)
		first->prev = slot;
	slot->next = first;
	slot->prev = NULL;
	slot->ram = ram;
	__set_bit(slot - meta->slot, meta->present);
	if (!meta->nr_present++)
		list_add(&meta->mapped, &stripe->mapped_tables);
	return 0;
}

static void rmap_unlink(struct gflux_pte_stripe *stripe, struct gflux_shadow_slot *slot)
{
	if (slot->next)
		slot->next->prev = slot->prev;
	if (slot->prev)
		slot->prev->next = slot->next;
	else if (slot->next)
		__xa_store(&stripe->rmap, slot->ram, slot->next, GFP_NOWAIT);
	else
		__xa_erase(&stripe->rmap, slot->ram);
}

static pte_t leaf_pte(struct page *page, unsigned int prot)
{
	/* RAM is mapped encrypted, like any user page, when SME is active. */
	return pfn_pte(page_to_pfn(page), __pgprot(__sme_set(pgprot_val(
		       (prot & PROT_WRITE) ? PAGE_SHARED :
		       ((prot & PROT_EXEC) ? PAGE_READONLY_EXEC : PAGE_READONLY)))));
}

static unsigned int leaf_prot(pte_t pte)
{
	return PROT_READ | (pte_write(pte) ? PROT_WRITE : 0) |
	       (pte_exec(pte) ? PROT_EXEC : 0);
}

/* Clear one leaf; the page is still in the host mapping. */
static bool zap_pte(struct gflux_aspace *aspace, pte_t *ptep)
{
	struct gflux_shadow_meta *meta;
	struct gflux_shadow_slot *slot;
	pte_t pte;

	if (!pte_present(*ptep))
		return false;
	pte = native_ptep_get_and_clear(ptep);
	if (pte_write(pte) && pte_dirty(pte))
		folio_mark_dirty(page_folio(pfn_to_page(pte_pfn(pte))));
	/* Supervisor leaves have a direct VA lookup and no user rmap. */
	if (!(pte_val(pte) & _PAGE_USER))
		return true;
	meta = (void *)virt_to_page(ptep)->private;
	slot = &meta->slot[ptep - meta->ptes];
	rmap_unlink(pte_stripe(aspace, meta->va), slot);
	__clear_bit(slot - meta->slot, meta->present);
	if (!--meta->nr_present)
		list_del(&meta->mapped);
	pr_debug("aspace revoke: va=%#lx exec=%u write=%u key=%u\n",
		 gflux_shadow_slot_va(slot), !!pte_exec(pte), !!pte_write(pte),
		 aspace->key);
	return true;
}

/*
 * Commit within one PTE table under its stripe lock. A present leaf may only be
 * upgraded in place; replacing or reducing it needs a revoke first.
 */
static int aspace_commit(struct gflux_mm_ctx *ctx, struct gflux_aspace *aspace,
			 unsigned long va, unsigned long hva, struct page **pages,
			 unsigned int nr, unsigned int prot, u64 epoch, u64 seq,
			 struct gflux_shadow_reserve *reserve)
{
	struct gflux_pte_stripe *stripe = pte_stripe(aspace, va);
	struct gflux_shadow_slot *slot;
	u64 watermark;
	unsigned int i;

	lockdep_assert_held(&stripe->rmap.xa_lock);
	slot = gflux_shadow_slot(aspace, va, reserve);
	if (IS_ERR(slot))
		return PTR_ERR(slot);

	/* Check after the directory is visible to a racing revoke. */
	watermark = READ_ONCE(aspace->watermark);
	if (READ_ONCE(ctx->dead) || READ_ONCE(aspace->sealed) || epoch < watermark ||
	    gflux_invalidate_retry(ctx, seq)) {
		pr_debug("aspace publish retry: va=%#lx key=%u\n", va, aspace->key);
		return -EAGAIN;
	}
	for (i = 0; i < nr; i++, slot++) {
		pte_t *ptep = gflux_shadow_slot_pte(slot);
		pte_t old = *ptep;

		if (pte_present(old)) {
			if (slot->ram != ram_page(hva + i * PAGE_SIZE) ||
			    pte_pfn(old) != page_to_pfn(pages[i]) || (leaf_prot(old) & ~prot))
				return -EAGAIN;
			if (leaf_prot(old) == prot)
				continue;
		} else if (rmap_link(stripe, slot, ram_page(hva + i * PAGE_SIZE))) {
			return -ENOMEM;
		}
		/* An upgrade may leave the old, stricter entry in a TLB; the
		 * application's #PF drops it.
		 */
		native_set_pte(ptep, leaf_pte(pages[i], prot));
		pr_debug("aspace publish: va=%#lx exec=%u write=%u key=%u\n", va + i * PAGE_SIZE,
			 !!(prot & PROT_EXEC), !!(prot & PROT_WRITE), aspace->key);
	}
	return 0;
}

static int publish_chunk(struct gflux_mm_ctx *ctx, struct gflux_aspace *aspace,
			 const struct gflux_pte_op *e, unsigned int skip,
			 unsigned int nr, u64 epoch, struct gflux_shadow_reserve *reserve)
{
	unsigned long va = e->va + ((unsigned long)skip << PAGE_SHIFT);
	unsigned long hva = e->hva + ((unsigned long)skip << PAGE_SHIFT);
	struct gflux_pte_stripe *stripe = pte_stripe(aspace, va);
	struct page *pages[GFLUX_PUBLISH_CHUNK];
	unsigned int i;
	int locked = 1, ret;
	long got = 0;
	u64 seq;

	gflux_shadow_reserve_fill(reserve);
	/*
	 * Reserve the reverse map entries so that linking under the lock does
	 * not allocate. A concurrent unlink may drop a reservation again; the
	 * store then allocates with GFP_NOWAIT and, failing that, the guest
	 * faults and publishes once more.
	 */
	for (i = 0; i < nr; i++) {
		if (xa_reserve(&stripe->rmap, ram_page(hva) + i, GFP_KERNEL))
			break;
	}
	if (i < nr) {
		ret = -ENOMEM;
		nr = i;
		goto release;
	}
	seq = gflux_invalidate_snapshot(ctx);
	mmap_read_lock(ctx->mm);
	got = get_user_pages_remote(ctx->mm, hva, nr,
				    (e->prot & PROT_WRITE) ? FOLL_WRITE : 0, pages, &locked);
	if (locked)
		mmap_read_unlock(ctx->mm);
	if (got == nr) {
		xa_lock(&stripe->rmap);
		ret = aspace_commit(ctx, aspace, va, hva, pages, nr, e->prot, epoch, seq,
				    reserve);
		xa_unlock(&stripe->rmap);
	} else {
		ret = got < 0 ? got : -EFAULT;
	}
	if (got > 0)
		release_pages(pages, got);
release:
	for (i = 0; i < nr; i++)
		xa_release(&stripe->rmap, ram_page(hva) + i);
	return ret;
}

static bool range_valid(unsigned long va, unsigned long nr)
{
	if (va < PAGE_SIZE || va >= GFLUX_PHYS_BASE || !PAGE_ALIGNED(va) ||
	    !nr || nr > (GFLUX_PHYS_BASE - va) >> PAGE_SHIFT)
		return false;
	return !IS_ENABLED(CONFIG_RING2) || va >= GFLUX_VMALLOC_END ||
	       va + (nr << PAGE_SHIFT) <= GFLUX_VMALLOC_START;
}

#ifdef CONFIG_GFLUX_PKS
/* Only the current application PCID can contain these translations. */
static void zap_local(pte_t *ptes, unsigned long start, unsigned long end, void *arg)
{
	struct gflux_root *root = arg;
	unsigned long va, pcid = root->cr3 & X86_CR3_PCID_MASK;

	for (va = start; va < end; va += PAGE_SIZE)
		if (zap_pte(root->aspace, &ptes[pte_index(va)]))
			invpcid_flush_one(pcid, va);
}

/* Two references exclude any other resident or sleeping binding. A
 * concurrent lookup may pin the object, but a new CPL2 BIND must take
 * aspace->root_lock before installing a slot. It will see the cleared PTEs.
 * Never wait or send IPIs from the application root.
 */
long gflux_pte_revoke_local(struct gflux_mm_ctx *ctx, struct gflux_root *root,
			    unsigned long va, unsigned long nr, u64 epoch)
{
	struct gflux_aspace *aspace = root->aspace;
	struct gflux_pte_stripe *stripe = pte_stripe(aspace, va);
	long ret = -EAGAIN;

	/* The service may be running on a different PCID from the app. */
	if (!cpu_feature_enabled(X86_FEATURE_INVPCID) || !(root->cr3 & X86_CR3_PCID_MASK))
		return ret;
	/* Delegate cross-table requests intact before clearing any leaf. */
	if (nr > GFLUX_LOCAL_REVOKE_PAGES || !range_valid(va, nr) ||
	    table_chunk(va, nr) != nr || !xa_trylock(&stripe->rmap))
		return ret;
	if (!spin_trylock(&aspace->root_lock))
		goto unlock;
	if (kref_read(&aspace->refs) == 2 && !aspace->sealed && !aspace->destroyed &&
	    !atomic_read(&aspace->pending_flushes) && !READ_ONCE(ctx->dead)) {
		WRITE_ONCE(aspace->watermark, max(aspace->watermark, epoch));
		gflux_shadow_walk(aspace->root, va, va + (nr << PAGE_SHIFT), zap_local, root);
		ret = 0;
	}
	spin_unlock(&aspace->root_lock);
unlock:
	xa_unlock(&stripe->rmap);
	return ret;
}
#endif

static bool publish_valid(const struct gflux_pte_op *e, unsigned long ram_end)
{
	return e->kind == GFLUX_PTE_OP_MODIFY &&
	       range_valid(e->va, e->nr) && e->nr <= PTRS_PER_PTE &&
	       (e->prot == PROT_READ || e->prot == (PROT_READ | PROT_WRITE) ||
		e->prot == (PROT_READ | PROT_EXEC)) &&
	       e->hva >= GFLUX_PHYS_BASE && e->hva < ram_end &&
	       PAGE_ALIGNED(e->hva) && e->nr <= (ram_end - e->hva) >> PAGE_SHIFT;
}

/*
 * The RUN path: interrupts off, nothing may sleep or allocate beyond the
 * thread's reserve or allocate without sleeping. Anything it cannot commit
 * is left to the ioctl.
 */
static bool publish_fast(struct gflux_mm_ctx *ctx, struct gflux_aspace *aspace,
			 struct gflux_shadow_reserve *reserve,
			 const struct gflux_pte_op *e, u64 epoch)
{
	struct page *pages[GFLUX_RUN_PUBLISH_MAX_PAGES];
	unsigned int done = 0;
	long got;
	u64 seq;

	if (READ_ONCE(ctx->dead) || current->mm != ctx->mm || e->nr > ARRAY_SIZE(pages))
		return false;
	seq = gflux_invalidate_snapshot(ctx);
	got = get_user_pages_fast_only(e->hva, e->nr,
				      (e->prot & PROT_WRITE) ? FOLL_WRITE : 0, pages);
	/* Retry the original request on a partial commit. Replaying the
	 * same leaves is idempotent and the epoch is checked per table.
	 */
	while (got == e->nr && done < e->nr) {
		unsigned long va = e->va + done * PAGE_SIZE;
		struct gflux_pte_stripe *stripe = pte_stripe(aspace, va);
		unsigned int nr = table_chunk(va, e->nr - done);
		int ret;

		if (!xa_trylock(&stripe->rmap))
			break;
		ret = aspace_commit(ctx, aspace, va, e->hva + done * PAGE_SIZE,
				    pages + done, nr, e->prot, epoch, seq, reserve);
		xa_unlock(&stripe->rmap);
		if (ret)
			break;
		done += nr;
	}
	while (got > 0)
		put_page(pages[--got]);
	return done == e->nr;
}

void gflux_pte_publish_run(struct gflux_mm_ctx *ctx, struct gflux_aspace *aspace,
			   struct gflux_shadow_reserve *reserve,
			   struct gflux_run_publish *shared, u32 count)
{
	unsigned long ram_end = smp_load_acquire(&ctx->ram_end);
	u32 key = READ_ONCE(shared->aspace_id), retry = 0;
	u64 epoch = READ_ONCE(shared->epoch);
	unsigned int i;

	if (count > ARRAY_SIZE(shared->entries) || key != aspace->key || !ram_end) {
		retry = U32_MAX;
		goto ack;
	}
	count = array_index_nospec(count - 1, ARRAY_SIZE(shared->entries)) + 1;
	for (i = 0; i < count; i++) {
		/* Validate and commit the same private copy of each request. */
		struct gflux_pte_op op = shared->entries[i];

		barrier();
		if (!publish_valid(&op, ram_end) ||
		    !publish_fast(ctx, aspace, reserve, &op, epoch))
			retry |= BIT(i);
	}
ack:
	WRITE_ONCE(shared->retry, retry);
	WRITE_ONCE(shared->count, 0);
}

struct zap {
	struct gflux_aspace *aspace;
	bool pending;
};

/* Register once, under the lock guarding the first cleared leaf. A
 * concurrent revoke finding that leaf empty must still wait for a flush.
 */
static void zap_pending(struct zap *zap)
{
	if (!zap->pending) {
		atomic_inc(&zap->aspace->pending_flushes);
		zap->pending = true;
	}
}

static void zap_flush(struct zap *zap, unsigned long start, unsigned long end)
{
	struct gflux_aspace *aspace = zap->aspace;
	unsigned int pending = atomic_read(&aspace->pending_flushes);

	/* Other revokers can cover different pages. A zero end requests
	 * a full flush, as do notifier callbacks and root teardown.
	 */
	if (!zap->pending || pending != 1 || READ_ONCE(aspace->sealed) ||
	    end - start > 16 * PAGE_SIZE)
		end = 0;
	if (pending || READ_ONCE(aspace->destroyed))
		gflux_switcher_flush(aspace, start, end);
	if (zap->pending)
		atomic_dec(&aspace->pending_flushes);
}

static void zap_table(pte_t *ptes, unsigned long start, unsigned long end, void *arg)
{
	struct zap *zap = arg;
	struct gflux_aspace *aspace = zap->aspace;
	spinlock_t *lock = aspace->key ? &pte_stripe(aspace, start)->rmap.xa_lock :
					&aspace->root_lock;
	unsigned long va;
	bool cleared = false;

	spin_lock(lock);
	for (va = start; va < end; va += PAGE_SIZE)
		cleared |= zap_pte(aspace, &ptes[pte_index(va)]);
	if (cleared)
		zap_pending(zap);
	spin_unlock(lock);
}

/* Drain one stripe at a time. The final zap unlinks the table. After a
 * reschedule a racing revoke may have drained the next table as well.
 */
static void seal_stripe(struct zap *zap, struct gflux_pte_stripe *stripe)
{
	struct gflux_shadow_meta *meta;

	xa_lock(&stripe->rmap);
	while ((meta = list_first_entry_or_null(&stripe->mapped_tables,
						struct gflux_shadow_meta, mapped))) {
		unsigned long start, end;

		zap_pending(zap);
		for_each_set_bitrange(start, end, meta->present, PTRS_PER_PTE) {
			for (; start < end; start++)
				zap_pte(zap->aspace, &meta->ptes[start]);
		}
		if (!list_empty(&stripe->mapped_tables))
			cond_resched_lock(&stripe->rmap.xa_lock);
	}
	xa_unlock(&stripe->rmap);
}

static void aspace_seal(struct gflux_aspace *aspace, u64 epoch)
{
	struct zap zap = { .aspace = aspace };
	unsigned int i;

	spin_lock(&aspace->root_lock);
	WRITE_ONCE(aspace->watermark, max(aspace->watermark, epoch));
	WRITE_ONCE(aspace->sealed, true);
	spin_unlock(&aspace->root_lock);

	/* Synchronize even with publishers that saw sealed == false but
	 * have not linked their first leaf yet.
	 */
	for (i = 0; i < aspace->nr_stripes; i++)
		seal_stripe(&zap, &aspace->stripes[i]);
	zap_flush(&zap, 0, 0);
}

int gflux_pte_batch(struct gflux_mm_ctx *ctx, unsigned long arg)
{
	struct gflux_shadow_reserve local = {}, *reserve = &local;
	unsigned long ram_end = smp_load_acquire(&ctx->ram_end);
	struct gflux_pte_batch batch;
	struct gflux_aspace *aspace;
	struct gflux_vcpu *vcpu;
	struct gflux_pte_op *ops = NULL;
	unsigned long first = ULONG_MAX, end = 0;
	u64 watermark = 0;
	struct zap zap;
	unsigned int i, skip, nr;
	bool any_revoke = false;
	int ret = 0, err;

	if (copy_from_user(&batch, (void __user *)arg, sizeof(batch)))
		return -EFAULT;
	if (batch.count > GFLUX_PTE_MAX_ENTRIES)
		return -EINVAL;
	if (batch.count) {
		ops = kcalloc(batch.count, sizeof(ops[0]), GFP_KERNEL);
		if (!ops)
			return -ENOMEM;
		if (copy_from_user(ops, u64_to_user_ptr(batch.ops),
				   batch.count * sizeof(ops[0]))) {
			ret = -EFAULT;
			goto free_ops;
		}
		for (i = 0; i < batch.count; i++) {
			ops[i].status = 0;
			if (ops[i].kind == GFLUX_PTE_OP_MODIFY) {
				if (!publish_valid(&ops[i], ram_end)) {
					ret = -EINVAL;
					goto free_ops;
				}
			} else if (ops[i].kind == GFLUX_PTE_OP_REVOKE) {
				if (!range_valid(ops[i].va, ops[i].nr)) {
					ret = -EINVAL;
					goto free_ops;
				}
				first = min(first, (unsigned long)ops[i].va);
				end = max(end, (unsigned long)ops[i].va +
					  ((unsigned long)ops[i].nr << PAGE_SHIFT));
				any_revoke = true;
				if (ops[i].epoch > watermark)
					watermark = ops[i].epoch;
			} else {
				ret = -EINVAL;
				goto free_ops;
			}
		}
	}
	aspace = gflux_aspace_get(ctx, batch.aspace_id);
	if (!aspace) {
		ret = -ENOENT;
		goto free_ops;
	}
	if (!batch.count) {
		aspace_seal(aspace, batch.epoch);
		goto put_aspace;
	}
	/* A host thread keeps its reserve between calls, refilled here for
	 * this call and for the next RUN, which cannot sleep.
	 */
	vcpu = gflux_current_vcpu(ctx);
	if (vcpu)
		reserve = &vcpu->binding.reserve;
	if (any_revoke) {
		spin_lock(&aspace->root_lock);
		WRITE_ONCE(aspace->watermark, max(aspace->watermark, watermark));
		spin_unlock(&aspace->root_lock);
	}
	zap = (struct zap){ .aspace = aspace };
	for (i = 0; i < batch.count; i++) {
		struct gflux_pte_op *op = &ops[i];

		if (op->kind == GFLUX_PTE_OP_REVOKE) {
			gflux_shadow_walk(aspace->root, op->va,
					  op->va + ((unsigned long)op->nr << PAGE_SHIFT),
					  zap_table, &zap);
			op->status = 0;
			continue;
		}
		for (skip = 0; skip < op->nr; skip += nr) {
			nr = min_t(unsigned int, op->nr - skip, GFLUX_PUBLISH_CHUNK);
			nr = table_chunk(op->va + skip * PAGE_SIZE, nr);
			err = publish_chunk(ctx, aspace, op, skip, nr, op->epoch, reserve);
			if (err) {
				op->status = err;
				break;
			}
		}
	}
	if (any_revoke)
		zap_flush(&zap, first, end);
	if (!vcpu)
		gflux_shadow_reserve_free(&local);
	if (copy_to_user(u64_to_user_ptr(batch.ops), ops,
			 batch.count * sizeof(ops[0])))
		ret = -EFAULT;
put_aspace:
	gflux_aspace_put(aspace);
free_ops:
	kfree(ops);
	return ret;
}

/*
 * Clear the aspace while it is still visible to the notifier, then remove it
 * from the context. Concurrent destroys are resolved by the destroyed flag.
 */
static int aspace_destroy(struct gflux_mm_ctx *ctx, struct gflux_aspace *aspace)
{
	bool first;

	spin_lock(&aspace->root_lock);
	first = !aspace->destroyed;
	WRITE_ONCE(aspace->destroyed, true);
	spin_unlock(&aspace->root_lock);
	if (!first)
		return -ENOENT;
	aspace_seal(aspace, 0);
	xa_erase(&ctx->aspaces, aspace->key);
	/* The context's reference. */
	gflux_aspace_put(aspace);
	return 0;
}

int gflux_aspace_destroy(struct gflux_mm_ctx *ctx, unsigned long id)
{
	struct gflux_aspace *aspace;
	int ret;

	if (!id || id > U32_MAX)
		return -EINVAL;
	aspace = gflux_aspace_get(ctx, id);
	if (!aspace)
		return -ENOENT;
	ret = aspace_destroy(ctx, aspace);
	gflux_aspace_put(aspace);
	return ret;
}

void gflux_aspace_destroy_all(struct gflux_mm_ctx *ctx)
{
	struct gflux_aspace *aspace;
	unsigned long index;

	xa_for_each(&ctx->aspaces, index, aspace)
		aspace_destroy(ctx, aspace);
	xa_destroy(&ctx->aspaces);
}

static void aspace_release(struct kref *ref)
{
	struct gflux_aspace *aspace = container_of(ref, struct gflux_aspace, refs);
	unsigned int i;

	/* Destroying it cleared every leaf; no CPU has it loaded any more. */
	gflux_shadow_free_root(aspace);
	for (i = 0; i < aspace->nr_stripes; i++)
		xa_destroy(&aspace->stripes[i].rmap);
	if (aspace->key)
		pr_debug("released aspace: key=%u\n", aspace->key);
	kfree_rcu(aspace, rcu);
}

/* Clear every leaf that translates guest RAM pages first..last. */
static void invalidate_aspace(struct gflux_aspace *aspace, unsigned long first,
			      unsigned long last)
{
	struct zap zap = { .aspace = aspace };
	unsigned int i, cleared = 0;

	for (i = 0; i < aspace->nr_stripes; i++) {
		struct xarray *rmap = &aspace->stripes[i].rmap;
		unsigned long index = first;
		unsigned int batch;

		do {
			xa_lock(rmap);
			for (batch = 0; batch < GFLUX_ZAP_BATCH; batch++) {
				struct gflux_shadow_slot *slot;

				/* Revisit this index until its alias chain is empty. */
				slot = xa_find(rmap, &index, last, XA_PRESENT);
				if (!slot)
					break;
				zap_pte(aspace, gflux_shadow_slot_pte(slot));
			}
			if (batch)
				zap_pending(&zap);
			xa_unlock(rmap);
			cleared += batch;
		} while (batch == GFLUX_ZAP_BATCH);
	}
	if (cleared)
		pr_debug("aspace invalidate: first=%#lx last=%#lx cleared=%u key=%u\n",
			 first, last, cleared, aspace->key);
	zap_flush(&zap, 0, 0);
}

static void invalidate_begin(struct gflux_mm_ctx *ctx)
{
	spin_lock(&ctx->invalidate_lock);
	ctx->invalidate_in_progress++;
	ctx->invalidate_seq++;
	spin_unlock(&ctx->invalidate_lock);
}

static void invalidate_end(struct gflux_mm_ctx *ctx)
{
	spin_lock(&ctx->invalidate_lock);
	ctx->invalidate_seq++;
	smp_wmb();
	ctx->invalidate_in_progress--;
	spin_unlock(&ctx->invalidate_lock);
}

/* Take one live reference per iteration. A disappearing entry must
 * not terminate an invalidation or skip the remaining application roots.
 * All keys fit in INT_MAX. No RCU section spans an IPI or a put.
 */
static struct gflux_aspace *gflux_aspace_next(struct gflux_mm_ctx *ctx, unsigned long *index)
{
	struct gflux_aspace *aspace;

	rcu_read_lock();
	while ((aspace = xa_find(&ctx->aspaces, index, INT_MAX, XA_PRESENT))) {
		(*index)++;
		if (kref_get_unless_zero(&aspace->refs))
			break;
	}
	rcu_read_unlock();
	return aspace;
}

static void invalidate_mappings(struct gflux_mm_ctx *ctx, unsigned long start, unsigned long end)
{
	struct gflux_aspace *aspace;
	unsigned long index = 0;

	/*
	 * Order invalidate_begin() before reading the bound. Either this scan
	 * sees a racing registration, or that registration (a locked cmpxchg)
	 * comes later and its publishers see the invalidation in progress.
	 */
	smp_mb();
#ifdef CONFIG_RING2
	/* Supervisor VAs equal host VAs. One walk clears all their aliases,
	 * including the root used before the first application is bound.
	 */
	if (start < GFLUX_IMAGE_END && end > GFLUX_VMALLOC_START) {
		struct zap zap = { .aspace = ctx->guest };

		gflux_shadow_walk(ctx->guest->root, max(start, GFLUX_VMALLOC_START),
				  min(end, GFLUX_IMAGE_END), zap_table, &zap);
		if (zap.pending)
			pr_debug("guest invalidate: start=%#lx end=%#lx\n", start, end);
		zap_flush(&zap, 0, 0);
	}
#endif
	start = max(start, (unsigned long)GFLUX_PHYS_BASE);
	end = min(end, smp_load_acquire(&ctx->ram_end));
	if (start >= end)
		return;
	while ((aspace = gflux_aspace_next(ctx, &index))) {
		invalidate_aspace(aspace, ram_page(start), ram_page(end - 1));
		gflux_aspace_put(aspace);
	}
}

/*
 * The host is about to remove guest RAM pages from its own mapping (reclaim,
 * migration, truncation, unmap). Clear their leaves and flush before the host
 * may free them; publications fail until invalidate_range_end, because the
 * host clears its own PTEs only after this returns.
 *
 * The callback never fails: it takes short spinlocks, waits for IPIs and marks
 * folios dirty without their lock, which a non-RT kernel allows in every
 * context that calls it. A start method that may fail could not have the
 * invalidate_range_end the publication protocol needs.
 */
static int mmu_invalidate_range_start(struct mmu_notifier *mn,
				      const struct mmu_notifier_range *range)
{
	struct gflux_mm_ctx *ctx = container_of(mn, struct gflux_mm_ctx, notifier);

	invalidate_begin(ctx);
	invalidate_mappings(ctx, range->start, range->end);
	return 0;
}

static void mmu_invalidate_range_end(struct mmu_notifier *mn,
				     const struct mmu_notifier_range *range)
{
	invalidate_end(container_of(mn, struct gflux_mm_ctx, notifier));
}

/* The host mm is going away: freeze publication for good and clear all. */
static void mmu_release(struct mmu_notifier *mn, struct mm_struct *mm)
{
	struct gflux_mm_ctx *ctx = container_of(mn, struct gflux_mm_ctx, notifier);

	WRITE_ONCE(ctx->dead, true);
	invalidate_begin(ctx);
	invalidate_mappings(ctx, 0, ULONG_MAX);
	invalidate_end(ctx);
}

static const struct mmu_notifier_ops gflux_mmu_notifier_ops = {
	.invalidate_range_start	= mmu_invalidate_range_start,
	.invalidate_range_end	= mmu_invalidate_range_end,
	.release		= mmu_release,
};

int gflux_aspace_notifier_register(struct gflux_mm_ctx *ctx)
{
	ctx->notifier.ops = &gflux_mmu_notifier_ops;
	spin_lock_init(&ctx->invalidate_lock);
	return mmu_notifier_register(&ctx->notifier, ctx->mm);
}
