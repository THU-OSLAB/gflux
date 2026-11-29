// SPDX-License-Identifier: GPL-2.0
/* Linux owns native hardware PTEs/COW; R0 binds roots and fences TLBs. */
#include <linux/mm.h>
#include <linux/rmap.h>
#include <asm/gflux-rmap-api.h>
#include <linux/irqflags.h>
#include <linux/overflow.h>
#include <linux/percpu.h>
#include <linux/sched.h>
#include <linux/slab.h>
#include <linux/swap.h>
#include <linux/pagewalk.h>

#include <asm/aspace.h>
#include <asm/mm_probe.h>
#include <asm/return.h>
#include <asm/rewrite.h>
#include <asm/r0_call.h>

#include <uapi/gflux/boot.h>

static DEFINE_PER_CPU(u64, gflux_active_mm_handle);
static DEFINE_PER_CPU(unsigned long, gflux_active_root);

/* Usually this is current->active_mm, including a kernel thread's borrowed
 * root. Explicit template switches (e.g. MM diagnostics) may differ: return
 * records must describe hardware, not infer it from the software reference.
 * Zero is the pre-switch boot state.
 */
unsigned long gflux_aspace_root(void)
{
	return this_cpu_read(gflux_active_root) ?: __pa(init_mm.pgd);
}

void gflux_rewrite_unpin(struct gflux_rewrite_pages *hold)
{
	unsigned long i;

	for (i = 0; i < hold->count; i++)
		put_page(hold->pages[i]);
	kvfree(hold->pages);
	*hold = (struct gflux_rewrite_pages) { };
}

int gflux_rewrite_pin(unsigned long address, unsigned long length,
			    struct gflux_rewrite_pages *hold)
{
	unsigned long count = length >> PAGE_SHIFT, i;
	long result;
	bool drained_all = false;

	*hold = (struct gflux_rewrite_pages) { };
	if (!gflux_range_valid(address, length) ||
	    !gflux_rewrite_owned_range(address, address + length))
		return -EINVAL;
	hold->pages = kvmalloc_array(count, sizeof(*hold->pages), GFP_KERNEL);
	if (!hold->pages)
		return -ENOMEM;
	while (hold->count < count) {
		result = get_user_pages_unlocked(address + hold->count * PAGE_SIZE,
			count - hold->count, hold->pages + hold->count, FOLL_WRITE);
		if (result <= 0) {
			result = result ?: -EFAULT;
			goto fail;
		}
		hold->count += result;
	}
	/* GUP/faults can leave ordinary LRU batch references behind. Drain the
	 * local batch first; only an unexpected count needs a cross-CPU drain.
	 */
	lru_add_drain();
	for (i = 0; i < count; i++) {
		struct page *page = hold->pages[i];

		if (page_count(page) != 2 && !drained_all) {
			lru_add_drain_all();
			drained_all = true;
		}
		/* Publication excludes new external GUPs; writable COW has run.
		 * Accept a sole anonymous base-page mapping and our one GUP ref.
		 * Pre-existing pins/references (including asynchronous I/O writers)
		 * cannot be revoked with a pkey. Refuse them, never certify mutable
		 * backing. Large-folio splitting/copying is a separate extension.
		 */
		if (PageCompound(page) || !PageAnon(page) || !PageAnonExclusive(page) ||
		    gflux_base_page_mapcount(page) != 1 || page_count(page) != 2) {
			result = -EBUSY;
			goto fail;
		}
	}
	return 0;
fail:
	gflux_rewrite_unpin(hold);
	return result;
}

int gflux_aspace_init(struct mm_struct *mm)
{
	long result;

	mm->context.aspace_handle = 0;
	result = gflux_abi_syscall3(GFLUX_R0_SYSCALL_MM_CREATE, __pa(mm->pgd),
				   mm == &init_mm, 0);
	if (result == -ENOMEM && mm != &init_mm) {
		/* The bounded R0 capability table can fill before the PT reserve.
		 * Retired task tails still own mm_count until RCU and their deferred
		 * cleanup finish. Do not reclaim a live root or increase the limit.
		 * mm_init has not published this new mm or taken its return_mutex.
		 */
		gflux_return_reclaim();
		result = gflux_abi_syscall3(GFLUX_R0_SYSCALL_MM_CREATE, __pa(mm->pgd), 0, 0);
		pr_info_ratelimited("gflux root reclaim: recovered=%u\n", result >= 0);
	}
	if (result < 0) {
		pr_warn_ratelimited("gflux root registration failed: error=%ld\n", result);
		return result;
	}
	mm->context.aspace_handle = result;
	return 0;
}

/* Linux's borrowed active_mm may remain while hardware uses the kernel root.
 * Call only in the scheduler's IRQ-off interval, as for switch_mm().
 */
bool gflux_aspace_is_active(struct mm_struct *mm)
{
	return this_cpu_read(gflux_active_mm_handle) ==
		(mm ? mm->context.aspace_handle : 0);
}

int gflux_aspace_switch(struct mm_struct *mm)
{
	u64 handle = mm ? mm->context.aspace_handle : 0;
	unsigned long flags;
	long result = 0;

	/* Keep the CPU-local cache and r0's active reference in one scheduling
	 * interval. Hardware TLB IPIs remain independent of software IRQ flags.
	 */
	local_irq_save(flags);
	if (this_cpu_read(gflux_active_mm_handle) == handle)
		goto out;
	gflux_return_invalidate();
	result = gflux_abi_syscall3(GFLUX_R0_SYSCALL_MM_SWITCH, handle, 0, 0);
	if (!result) {
		this_cpu_write(gflux_active_mm_handle, handle);
		this_cpu_write(gflux_active_root, __pa(mm ? mm->pgd : init_mm.pgd));
	}
out:
	local_irq_restore(flags);
	return result;
}

void gflux_aspace_release(struct mm_struct *mm)
{
	u64 handle = mm->context.aspace_handle;
	unsigned long flags;

	if (!handle)
		return;
	/* pgd_free unregisters before Linux can recycle the native PGD. Borrowed
	 * roots hold Linux mm_count and are switched out before their last drop;
	 * R0 must not retain an active reference beyond that Linux lifetime.
	 */
	local_irq_save(flags);
	if (this_cpu_read(gflux_active_mm_handle) == handle)
		BUG_ON(gflux_aspace_switch(NULL));
	BUG_ON(gflux_abi_syscall3(GFLUX_R0_SYSCALL_MM_DESTROY, handle, 0, 0));
	mm->context.aspace_handle = 0;
	local_irq_restore(flags);
}

int gflux_aspace_invalidate(struct mm_struct *mm, unsigned long start, unsigned long end)
{
	u64 stamp;
	int result;

	if (!mm || !mm->context.aspace_handle || start >= end)
		return 0;
	stamp = gflux_mm_probe_begin();
	result = gflux_abi_syscall3(GFLUX_R0_SYSCALL_MM_INVALIDATE,
				 mm->context.aspace_handle, start, end);
	gflux_mm_probe_fence_end(stamp, start, end);
	return result;
}

struct rekey_walk {
	bool check, begin;
};

static int rekey_pte(pte_t *ptep, unsigned long address, unsigned long end,
		     struct mm_walk *walk)
{
	struct rekey_walk *state = walk->private;
	unsigned long old = READ_ONCE(ptep->pte), next;

	if (state->check)
		return !(old & _PAGE_PRESENT) ||
		       (state->begin && !(old & _PAGE_NX)) ? -EPERM : 0;
	do {
		BUG_ON(!(old & _PAGE_PRESENT));
		next = old & ~_PAGE_PKEY_MASK;
		if (!state->begin)
			next |= _PAGE_APP_KEY;
	} while (!try_cmpxchg(&ptep->pte, &old, next));
	return 0;
}

static int rekey_hole(unsigned long address, unsigned long end, int depth,
		      struct mm_walk *walk)
{
	return -EFAULT;
}

static int rekey_test(unsigned long address, unsigned long end, struct mm_walk *walk)
{
	/* The preceding pin step admits only private anonymous base pages. */
	return walk->vma->vm_flags & (VM_HUGETLB | VM_PFNMAP | VM_SHARED) ? -EPERM : 0;
}

static const struct mm_walk_ops rekey_ops = {
	.pte_entry = rekey_pte, .pte_hole = rekey_hole, .test_walk = rekey_test,
};

static int rewrite_change(struct mm_struct *mm, unsigned long address,
			  unsigned long length, bool begin)
{
	struct rekey_walk state = { .check = true, .begin = begin };
	int error;

	if (!mm || !gflux_range_valid(address, length) ||
	    !gflux_rewrite_owned_range(address, address + length))
		return -EINVAL;
	lockdep_assert_held(&mm->context.rewrite_mutex);
	if (READ_ONCE(mm->context.rewrite_quarantined) == begin)
		return -EINVAL;
	mmap_read_lock(mm);
	error = walk_page_range(mm, address, address + length, &rekey_ops, &state);
	if (!error) {
		WRITE_ONCE(mm->context.rewrite_quarantined, begin);
		state.check = false;
		BUG_ON(walk_page_range(mm, address, address + length, &rekey_ops, &state));
		/* Pkey changes also need a fence before other CPUs can use the
		 * range. No R0 rewrite operation or shadow state exists.
		 */
		BUG_ON(gflux_aspace_invalidate(mm, address, address + length));
	}
	mmap_read_unlock(mm);
	return error;
}

int gflux_aspace_rewrite_begin(struct mm_struct *mm, unsigned long address, unsigned long length)
{
	return rewrite_change(mm, address, length, true);
}

int gflux_aspace_rewrite_end(struct mm_struct *mm, unsigned long address, unsigned long length)
{
	return rewrite_change(mm, address, length, false);
}
