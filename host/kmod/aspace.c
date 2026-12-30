// SPDX-License-Identifier: GPL-2.0
/*
 * Application roots track guest processes through publish and revoke.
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
 * Directory creation takes root_lock before the leaf stripe is locked.
 * Revokes and destruction drop root_lock before walking.
 * The context's invalidate_lock is never nested with either lock.
 */
#define pr_fmt(fmt) "gflux_mm: " fmt

#include <linux/irq_work.h>
#include <linux/mem_encrypt.h>
#include <linux/mm.h>
#include <linux/workqueue.h>
#include <linux/mman.h>
#include <linux/nospec.h>
#include <asm/invpcid.h>
#include <linux/slab.h>
#include <linux/sched.h>
#include "mm.h"
#include "switcher.h"
#include <gflux/layout.h>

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
	if (aspace->nr_stripes == 1)
		return &aspace->stripes[0];
	return &aspace->stripes[(va >> PMD_SHIFT) % GFLUX_PTE_STRIPES];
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

static struct gflux_aspace *gflux_aspace_alloc(unsigned int nr_stripes)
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

int gflux_aspace_create(struct gflux_mm_ctx *ctx)
{
	struct gflux_aspace *aspace;
	unsigned long index = 0;
	bool parallel;
	int ret;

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
	if (cmpxchg_release(&ctx->ram_end, 0, GFLUX_PHYS_BASE + size))
		return -EBUSY;
	return 0;
}

/*
 * A publication samples the sequence before GUP and commits under the leaf
 * lock only if no invalidation started or ran meanwhile: the host may have
 * removed the page from its mapping after GUP found it.
 */
static u64 gflux_invalidate_snapshot(struct gflux_mm_ctx *ctx)
{
	u64 seq = READ_ONCE(ctx->invalidate_seq);

	smp_rmb();
	return seq;
}

static bool gflux_invalidate_retry(struct gflux_mm_ctx *ctx, u64 seq)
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
	pgprot_t flags;

	if (prot & PROT_WRITE)
		flags = (prot & PROT_EXEC) ? PAGE_SHARED_EXEC : PAGE_SHARED;
	else
		flags = (prot & PROT_EXEC) ? PAGE_READONLY_EXEC : PAGE_READONLY;
	/* RAM is mapped encrypted, like any user page, when SME is active. */
	return pfn_pte(page_to_pfn(page), __pgprot(__sme_set(pgprot_val(flags))));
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
	meta = gflux_shadow_pte_meta(ptep);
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
			 struct gflux_shadow_slot *slot)
{
	struct gflux_pte_stripe *stripe = pte_stripe(aspace, va);
	u64 watermark;
	unsigned int i;

	lockdep_assert_held(&stripe->rmap.xa_lock);

	/* Check after the directory is visible to a racing revoke. */
	watermark = READ_ONCE(aspace->watermark);
	if (READ_ONCE(ctx->dead) || READ_ONCE(aspace->destroyed) || epoch < watermark ||
	    gflux_invalidate_retry(ctx, seq)) {
		pr_debug("aspace publish retry: va=%#lx key=%u\n", va, aspace->key);
		return -EAGAIN;
	}
	for (i = 0; i < nr; i++, slot++) {
		pte_t *ptep = gflux_shadow_slot_pte(slot);
		pte_t old = *ptep;
		pte_t pte;

		if (pte_present(old)) {
			if (slot->ram != ram_page(hva + i * PAGE_SIZE) ||
			    pte_pfn(old) != page_to_pfn(pages[i]) || (leaf_prot(old) & ~prot))
				return -EAGAIN;
			if (leaf_prot(old) == prot)
				continue;
		} else if (rmap_link(stripe, slot, ram_page(hva + i * PAGE_SIZE))) {
			return -ENOMEM;
		}
		pte = leaf_pte(pages[i], prot);
		/*
		 * Keep a writable leaf dirty on in-place upgrade (RW -> RWX)
		 * so concurrent hardware dirty-bit updates are never wiped.
		 */
		if (pte_present(old) && pte_write(old))
			pte = pte_mkdirty(pte);
		/* An upgrade may leave the old, stricter entry in a TLB; the
		 * application's #PF drops it.
		 */
		native_set_pte(ptep, pte);
		pr_debug("aspace publish: va=%#lx exec=%u write=%u key=%u\n", va + i * PAGE_SIZE,
			 !!(prot & PROT_EXEC), !!(prot & PROT_WRITE), aspace->key);
	}
	return 0;
}

/*
 * Resolve and commit one within-table chunk for gflux_pte_batch().
 * noinline keeps the page pointer array off gflux_pte_batch()'s stack frame.
 */
static noinline int publish_chunk(struct gflux_mm_ctx *ctx, struct gflux_aspace *aspace,
				  const struct gflux_pte_op *e, unsigned int skip,
				  unsigned int nr, u64 epoch)
{
	unsigned long va = e->va + ((unsigned long)skip << PAGE_SHIFT);
	unsigned long hva = e->hva + ((unsigned long)skip << PAGE_SHIFT);
	struct gflux_pte_stripe *stripe = pte_stripe(aspace, va);
	unsigned int gup_flags = (e->prot & PROT_WRITE) ? FOLL_WRITE : 0;
	struct gflux_shadow_slot *slot;
	struct page *pages[GFLUX_PUBLISH_CHUNK];
	unsigned int i;
	int ret;
	long got;
	u64 seq;

	slot = gflux_shadow_slot(aspace, va, GFP_KERNEL);
	if (!slot)
		return -ENOMEM;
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
	/* chardev.c guarantees current->mm == ctx->mm, so try lockless GUP first. */
	seq = gflux_invalidate_snapshot(ctx);
	got = get_user_pages_fast_only(hva, nr, gup_flags, pages);
	if (got != nr) {
		int locked = 1;

		if (got > 0)
			release_pages(pages, got);
		seq = gflux_invalidate_snapshot(ctx);
		mmap_read_lock(ctx->mm);
		got = get_user_pages_remote(ctx->mm, hva, nr, gup_flags, pages, &locked);
		if (locked)
			mmap_read_unlock(ctx->mm);
	}
	if (got == nr) {
		xa_lock(&stripe->rmap);
		ret = aspace_commit(ctx, aspace, va, hva, pages, nr, e->prot, epoch, seq,
				    slot);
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
	return va >= PAGE_SIZE && va < GFLUX_PHYS_BASE && PAGE_ALIGNED(va) &&
	       nr && nr <= (GFLUX_PHYS_BASE - va) >> PAGE_SHIFT;
}

static bool publish_valid(const struct gflux_pte_op *e, unsigned long ram_end)
{
	return e->kind == GFLUX_PTE_OP_MODIFY &&
	       range_valid(e->va, e->nr) && e->nr <= PTRS_PER_PTE &&
	       (e->prot & PROT_READ) && !(e->prot & ~(PROT_READ | PROT_WRITE | PROT_EXEC)) &&
	       e->hva >= GFLUX_PHYS_BASE && e->hva < ram_end &&
	       PAGE_ALIGNED(e->hva) && e->nr <= (ram_end - e->hva) >> PAGE_SHIFT;
}

/*
 * Defer any final page put from hard-IRQs-off publish_fast() to process context:
 * __folio_put() can take IRQ-unsafe locks or re-enable interrupts.
 */
struct gflux_cpu_put {
	struct irq_work irq_work;
	struct work_struct work;
	unsigned int nr;
	struct page *pages[GFLUX_RUN_PUBLISH_MAX_PAGES];
} ____cacheline_aligned_in_smp;

static DEFINE_PER_CPU_ALIGNED(struct gflux_cpu_put, gflux_cpu_puts);

static void deferred_put_work(struct work_struct *work)
{
	struct gflux_cpu_put *cpu_put = container_of(work, struct gflux_cpu_put, work);
	unsigned int nr = smp_load_acquire(&cpu_put->nr);

	release_pages(cpu_put->pages, nr);
	smp_store_release(&cpu_put->nr, 0);
}

static void deferred_put_irq_work(struct irq_work *iw)
{
	struct gflux_cpu_put *cpu_put = container_of(iw, struct gflux_cpu_put, irq_work);

	schedule_work(&cpu_put->work);
}

void __init gflux_aspace_init(void)
{
	int cpu;

	for_each_possible_cpu(cpu) {
		struct gflux_cpu_put *cpu_put = per_cpu_ptr(&gflux_cpu_puts, cpu);

		init_irq_work(&cpu_put->irq_work, deferred_put_irq_work);
		INIT_WORK(&cpu_put->work, deferred_put_work);
	}
}

void gflux_aspace_exit(void)
{
	int cpu;

	for_each_possible_cpu(cpu) {
		struct gflux_cpu_put *cpu_put = per_cpu_ptr(&gflux_cpu_puts, cpu);

		irq_work_sync(&cpu_put->irq_work);
		flush_work(&cpu_put->work);
	}
}

/*
 * RUN uses only nonblocking allocation and trylocks with IRQs off.
 */
static bool publish_fast(struct gflux_mm_ctx *ctx, struct gflux_aspace *aspace,
			 const struct gflux_pte_op *e, u64 epoch)
{
	struct gflux_cpu_put *cpu_put = this_cpu_ptr(&gflux_cpu_puts);
	struct page *pages[GFLUX_RUN_PUBLISH_MAX_PAGES];
	unsigned int done = 0, defer = 0;
	long got;
	u64 seq;

	/* RUN runs only on a registered host thread (current->mm == ctx->mm);
	 * aspace_commit() checks ctx->dead under the stripe lock.
	 */
	if (e->nr > ARRAY_SIZE(pages) || smp_load_acquire(&cpu_put->nr))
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
		struct gflux_shadow_slot *slot;
		int ret;

		slot = gflux_shadow_slot(aspace, va, GFP_NOWAIT | __GFP_NOWARN);
		if (!slot || !xa_trylock(&stripe->rmap))
			break;
		ret = aspace_commit(ctx, aspace, va, e->hva + done * PAGE_SIZE,
				    pages + done, nr, e->prot, epoch, seq, slot);
		xa_unlock(&stripe->rmap);
		if (ret)
			break;
		done += nr;
	}
	while (got > 0) {
		struct page *page = pages[--got];
		struct folio *folio = page_folio(page);

		if (folio_is_zone_device(folio) ||
		    !atomic_add_unless(&folio->_refcount, -1, 1))
			cpu_put->pages[defer++] = page;
	}
	if (defer) {
		smp_store_release(&cpu_put->nr, defer);
		irq_work_queue(&cpu_put->irq_work);
	}
	return done == e->nr;
}

void gflux_pte_publish_run(struct gflux_mm_ctx *ctx, struct gflux_aspace *aspace,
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
		    !publish_fast(ctx, aspace, &op, epoch))
			retry |= BIT(i);
	}
ack:
	WRITE_ONCE(shared->retry, retry);
	WRITE_ONCE(shared->count, 0);
}

struct zap {
	struct gflux_aspace *aspace;
	bool pending;
	bool wrprotect;
};

/* Register under the lock guarding the first changed leaf. A concurrent
 * restriction that finds nothing left to change must still wait for a flush.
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
	if (!zap->pending || pending != 1 || READ_ONCE(aspace->destroyed) ||
	    end - start > 16 * PAGE_SIZE)
		end = 0;
	if (pending || READ_ONCE(aspace->destroyed))
		gflux_switcher_flush(aspace, start, end);
	if (zap->pending)
		atomic_dec(&aspace->pending_flushes);
}

/* Keep the leaf and its reverse mapping. x86 updates the write and
 * saved dirty bits atomically against hardware A/D updates. Account the
 * dirty page now because a later zap will see a read-only PTE.
 */
static bool wrprotect_leaf(pte_t *ptep, unsigned long va)
{
	pte_t pte = READ_ONCE(*ptep);

	if (!pte_present(pte) || !pte_write(pte))
		return false;
	/* The x86 helper needs no mm for a standalone shadow table. */
	ptep_set_wrprotect(NULL, va, ptep);
	pte = READ_ONCE(*ptep);
	if (pte_dirty(pte))
		folio_mark_dirty(page_folio(pfn_to_page(pte_pfn(pte))));
	return true;
}

static void zap_table(pte_t *ptes, unsigned long start, unsigned long end, void *arg)
{
	struct zap *zap = arg;
	struct gflux_aspace *aspace = zap->aspace;
	spinlock_t *lock = &pte_stripe(aspace, start)->rmap.xa_lock;
	unsigned long va;
	bool changed = false;

	spin_lock(lock);
	for (va = start; va < end; va += PAGE_SIZE) {
		pte_t *ptep = &ptes[pte_index(va)];

		changed |= zap->wrprotect ? wrprotect_leaf(ptep, va) : zap_pte(aspace, ptep);
	}
	if (changed)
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

int gflux_pte_batch(struct gflux_mm_ctx *ctx, unsigned long arg)
{
	unsigned long ram_end = smp_load_acquire(&ctx->ram_end);
	struct gflux_pte_batch batch;
	struct gflux_pte_op ops[GFLUX_PTE_MAX_ENTRIES];
	struct gflux_aspace *aspace;
	unsigned long first = ULONG_MAX, end = 0;
	struct zap zap;
	unsigned int i, skip, nr;
	int ret = 0, err;

	if (copy_from_user(&batch, (void __user *)arg, sizeof(batch)))
		return -EFAULT;
	if (!batch.count || batch.count > GFLUX_PTE_MAX_ENTRIES)
		return -EINVAL;
	if (copy_from_user(ops, u64_to_user_ptr(batch.ops),
			   batch.count * sizeof(ops[0])))
		return -EFAULT;
	for (i = 0; i < batch.count; i++) {
		ops[i].status = 0;
		if (ops[i].kind == GFLUX_PTE_OP_MODIFY) {
			if (!publish_valid(&ops[i], ram_end))
				return -EINVAL;
		} else if (ops[i].kind == GFLUX_PTE_OP_REVOKE ||
			   ops[i].kind == GFLUX_PTE_OP_WRPROTECT) {
			if (!range_valid(ops[i].va, ops[i].nr))
				return -EINVAL;
		} else {
			return -EINVAL;
		}
	}
	aspace = gflux_aspace_get(ctx, batch.aspace_id);
	if (!aspace)
		return -ENOENT;
	zap = (struct zap){ .aspace = aspace };
	for (i = 0; i < batch.count; i++) {
		struct gflux_pte_op *op = &ops[i];

		if (op->kind != GFLUX_PTE_OP_MODIFY) {
			unsigned long op_end = op->va + ((unsigned long)op->nr << PAGE_SHIFT);

			spin_lock(&aspace->root_lock);
			WRITE_ONCE(aspace->watermark, max(aspace->watermark, op->epoch));
			spin_unlock(&aspace->root_lock);
			first = min(first, (unsigned long)op->va);
			end = max(end, op_end);
			zap.wrprotect = op->kind == GFLUX_PTE_OP_WRPROTECT;
			gflux_shadow_walk(aspace->root, op->va, op_end, zap_table, &zap);
			continue;
		}
		/* Flush prior zaps before installing replacements so no vCPU
		 * observes a split-brain TLB view across the same VA.
		 */
		if (end) {
			zap_flush(&zap, first, end);
			zap = (struct zap){ .aspace = aspace };
			first = ULONG_MAX;
			end = 0;
		}
		for (skip = 0; skip < op->nr; skip += nr) {
			nr = min_t(unsigned int, op->nr - skip, GFLUX_PUBLISH_CHUNK);
			nr = table_chunk(op->va + skip * PAGE_SIZE, nr);
			err = publish_chunk(ctx, aspace, op, skip, nr, op->epoch);
			if (err) {
				op->status = err;
				break;
			}
		}
	}
	if (end)
		zap_flush(&zap, first, end);
	if (copy_to_user(u64_to_user_ptr(batch.ops), ops,
			 batch.count * sizeof(ops[0])))
		ret = -EFAULT;

	gflux_aspace_put(aspace);
	return ret;
}

/*
 * Clear the aspace while it is still visible to the notifier, then remove it
 * from the context. Concurrent destroys are resolved by the destroyed flag.
 */
static int aspace_destroy(struct gflux_mm_ctx *ctx, struct gflux_aspace *aspace)
{
	struct zap zap = { .aspace = aspace };
	unsigned int i;

	spin_lock(&aspace->root_lock);
	if (aspace->destroyed) {
		spin_unlock(&aspace->root_lock);
		return -ENOENT;
	}
	WRITE_ONCE(aspace->destroyed, true);
	spin_unlock(&aspace->root_lock);

	/* Synchronize with publishers that passed the lifetime check but
	 * have not linked their first leaf yet. Flush before key reuse.
	 */
	for (i = 0; i < aspace->nr_stripes; i++)
		seal_stripe(&zap, &aspace->stripes[i]);
	zap_flush(&zap, 0, 0);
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
