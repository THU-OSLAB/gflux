// SPDX-License-Identifier: GPL-2.0
/* Task/mm-owned read-only restore operands and deferred reclamation. */
#include <linux/mm.h>
#include <linux/init.h>
#include <linux/idr.h>
#include <linux/irqflags.h>
#include <linux/percpu.h>
#include <linux/preempt.h>
#include <linux/rcupdate.h>
#include <linux/sched/mm.h>
#include <linux/slab.h>
#include <linux/workqueue.h>

#include <asm/runtime.h>
#include <asm/current.h>
#include <asm/aspace.h>
#include <asm/return.h>
#include <asm/ptpool.h>
#include <asm/mm_probe.h>
#include <asm/gflux-workqueue-api.h>

struct gflux_return_state {
	struct mm_struct *mm;
	struct page *page;
	unsigned long address;
	unsigned int slot, offset;
#ifdef CONFIG_GFLUX_SELFTEST
	bool probe_pending;
#endif
	struct work_struct free_work;
};

/* A task tail pins its mm (and R0 root capability) past the last mmput.
 * Keep its deferred destruction in a flushable, reclaim-safe domain, rather
 * than making an address-space allocation wait for unrelated system work.
 */
static struct workqueue_struct *return_free_wq;

static int __init return_work_init(void)
{
	return_free_wq = alloc_workqueue("gflux-return-free",
				       WQ_MEM_RECLAIM | GFLUX_WQ_PERCPU, 0);
	return return_free_wq ? 0 : -ENOMEM;
}
core_initcall(return_work_init);

void gflux_return_reclaim(void)
{
	/* Called only from new-mm admission, with no return_mutex held. Normal
	 * exit can retire inline storage synchronously; overflow and atomic
	 * cleanup still queue work before task_struct's RCU destruction.
	 * A grace period alone does not finish the work. Work queued after
	 * this barrier/flush snapshot may remain; admission retries only once.
	 */
	might_sleep();
	if (!return_free_wq)
		return;
	rcu_barrier();
	flush_workqueue(return_free_wq);
}

/* These private directories are outside the Linux VMA tree. Allocation and
 * publication are serialized by return_mutex, never by an App-owned value.
 * Partial allocation remains owned by the mm and is reclaimed at pgd_free.
 */
static unsigned long *return_pte(struct mm_struct *mm, unsigned long address,
				 bool allocate)
{
	unsigned long *table = (void *)mm->pgd, *entry;
	unsigned int level;

	lockdep_assert_held(&mm->context.return_mutex);
	for (level = 4; level > 1; level--) {
		entry = table + ((address >> (PAGE_SHIFT + 9 * (level - 1))) & 511);
		if (!READ_ONCE(*entry)) {
			void *child;

			if (!allocate)
				return NULL;
			child = gflux_pt_alloc_reclaim(mm, level - 1);
			if (!child)
				return NULL;
			gflux_pt_link(entry, __pa(child) | _PAGE_TABLE, level);
		}
		BUG_ON((*entry & ~GFLUX_PFN_MASK) != _PAGE_TABLE &&
		       (*entry & ~GFLUX_PFN_MASK) != (_PAGE_TABLE | _PAGE_ACCESSED));
		table = __va(*entry & GFLUX_PFN_MASK);
	}
	return table + ((address >> PAGE_SHIFT) & 511);
}

static int alloc_return(struct task_struct *task)
{
	struct mm_struct *mm = task->mm;
	struct gflux_return_state *state;
	unsigned long *pte;
	int slot, error = -ENOMEM;

	if (!mm)
		return 0;
	/* Exec/dup_mmap completed the private, resident header before task
	 * publication. CLONE_VM reuses that ready mm; no second mmap transaction.
	 */
	if (WARN_ON_ONCE(!mm->context.runtime_header))
		return -EINVAL;
	if (!return_free_wq)
		return -ENOMEM;
	BUG_ON(task->thread.return_state);
	state = kzalloc(sizeof(*state), GFP_KERNEL);
	if (!state)
		return -ENOMEM;
	mutex_lock(&mm->context.return_mutex);
	slot = ida_alloc_range(mm->context.return_slots, 0,
		(GFLUX_RETURN_END - GFLUX_RETURN_BASE) / PAGE_SIZE - 1, GFP_KERNEL);
	if (slot < 0) {
		error = slot;
		goto unlock;
	}
	state->slot = slot;
	if (slot < GFLUX_RUNTIME_RETURN_SLOTS) {
		/* mm_count below pins the context's header-page reference even
		 * after exit_mmap removes its VMA. Never share across different mms.
		 */
		state->page = mm->context.runtime_header;
		state->offset = offsetof(struct gflux_rodata, return_operands) +
			slot * sizeof(struct gflux_runtime_operands);
		state->address = GFLUX_RUNTIME_HEADER_ADDR + state->offset;
		memset(page_address(state->page) + state->offset, 0,
		       sizeof(struct gflux_runtime_operands));
	} else {
		state->page = alloc_page(GFP_KERNEL | __GFP_ZERO);
		if (!state->page)
			goto free_slot;
		state->address = GFLUX_RETURN_BASE +
			(unsigned long)(slot - GFLUX_RUNTIME_RETURN_SLOTS) * PAGE_SIZE;
		pte = return_pte(mm, state->address, true);
		if (!pte) {
			__free_page(state->page);
			goto free_slot;
		}
		BUG_ON(*pte || gflux_pt_frame(page_to_phys(state->page)));
		/* Overflow aliases retain the same private read-only mapping. */
		gflux_pt_check_mapping(mm, state->address, pte, 1);
		WRITE_ONCE(*pte, page_to_phys(state->page) | _PAGE_PRESENT | _PAGE_USER |
			   _PAGE_NX | _PAGE_SHARED_KEY);
	}
	state->mm = mm;
#ifdef CONFIG_GFLUX_SELFTEST
	state->probe_pending = true;
#endif
	mmgrab(mm);
	task->thread.return_state = state;
	mutex_unlock(&mm->context.return_mutex);
	return 0;
free_slot:
	ida_free(mm->context.return_slots, slot);
unlock:
	mutex_unlock(&mm->context.return_mutex);
	kfree(state);
	return error;
}

int gflux_return_alloc(struct task_struct *task)
{
	u64 stamp = gflux_mm_probe_begin();
	int error = alloc_return(task);

	gflux_mm_probe_end(GFLUX_MM_FORK_RETURN, stamp);
	return error;
}

static void free_return_state(struct gflux_return_state *state)
{
	struct mm_struct *mm = state->mm;
	unsigned long *pte;

	mutex_lock(&mm->context.return_mutex);
	if (state->slot < GFLUX_RUNTIME_RETURN_SLOTS) {
		/* The task cannot return here again: exit invalidates its CPU
		 * record, exec switches roots, failed children were never runnable.
		 * No PTE changes or page reuse occur, so there is no TLB revocation.
		 */
		BUG_ON(state->page != mm->context.runtime_header);
		memset(page_address(state->page) + state->offset, 0,
		       sizeof(struct gflux_runtime_operands));
	} else {
		pte = return_pte(mm, state->address, false);
		BUG_ON(!pte || (*pte & GFLUX_PFN_MASK) != page_to_phys(state->page));
		gflux_pt_exchange(pte, 0);
		BUG_ON(gflux_aspace_invalidate(mm, state->address, state->address + PAGE_SIZE));
	}
	ida_free(mm->context.return_slots, state->slot);
	mutex_unlock(&mm->context.return_mutex);
	if (state->slot >= GFLUX_RUNTIME_RETURN_SLOTS)
		__free_page(state->page);
	kfree(state);
	mmdrop(mm);
}

static void return_free_work(struct work_struct *work)
{
	free_return_state(container_of(work, struct gflux_return_state, free_work));
}

void gflux_return_release(struct task_struct *task)
{
	struct gflux_return_state *state = task->thread.return_state;

	task->thread.return_state = NULL;
	if (state) {
		/* Normal exit has dropped mm_users and revoked its return record;
		 * exec has switched to another root. Inline slots need no unmap or
		 * hardware fence, so do not wake a workqueue just to free one slot.
		 * Keep all non-current/atomic/IRQ-off and overflow cleanup deferred.
		 */
		if (task == current && current->mm != state->mm &&
		    state->slot < GFLUX_RUNTIME_RETURN_SLOTS &&
		    !in_atomic() && !irqs_disabled()) {
			free_return_state(state);
			return;
		}
		/* arch_release_task_struct may run from an RCU softirq. */
		INIT_WORK(&state->free_work, return_free_work);
		queue_work(return_free_wq, &state->free_work);
	}
}

static void free_return_directory(unsigned long *table, unsigned int level)
{
	unsigned int i;

	for (i = 0; i < PTRS_PER_PTE; i++) {
		unsigned long entry = READ_ONCE(table[i]);

		if (!entry)
			continue;
		BUG_ON(level == 1 || (entry & _PAGE_PSE));
		free_return_directory(__va(entry & GFLUX_PFN_MASK), level - 1);
		gflux_pt_link(table + i, 0, level);
		gflux_pt_free(__va(entry & GFLUX_PFN_MASK));
	}
}

void gflux_return_free_tables(struct mm_struct *mm)
{
	unsigned long address, *root = (void *)mm->pgd;

	/* Called only after R0 has destroyed the root capability. Each live
	 * task tail holds mm_count, so all leaves and their fences are gone.
	 */
	for (address = GFLUX_RETURN_BASE; address < GFLUX_RETURN_END; address += PGDIR_SIZE) {
		unsigned long *slot = root + pgd_index(address), entry = *slot;

		if (!entry)
			continue;
		free_return_directory(__va(entry & GFLUX_PFN_MASK), 3);
		gflux_pt_link(slot, 0, 4);
		gflux_pt_free(__va(entry & GFLUX_PFN_MASK));
	}
}

/* Called with local IRQs disabled after the final return record is captured. */
unsigned long gflux_return_operands(const struct gflux_return_context *record,
				   unsigned long *variant)
{
	struct gflux_return_state *state = current->thread.return_state;
	unsigned int cpu = raw_smp_processor_id();

	BUG_ON(!state || state->mm != current->mm);
	memcpy(page_address(state->page) + state->offset, record,
	       offsetof(struct gflux_return_context, ip));
	gflux_runtime_return_target(cpu, record->ip);
	*variant = cpu * GFLUX_RETURN_VARIANTS;
#ifdef CONFIG_GFLUX_SELFTEST
	if (state->probe_pending) {
		static atomic_t next_probe = ATOMIC_INIT(0);

		state->probe_pending = false;
		*variant += 1 + (unsigned int)atomic_inc_return(&next_probe) % 5;
	}
#endif
	return state->address;
}
