// SPDX-License-Identifier: GPL-2.0
/*
 * Disjoint MM transactions share only a short tree lock. A waiter retains the
 * conflicting transaction before dropping that lock; removal wakes readers,
 * and the last reference frees it after all wait predicates have completed.
 * No mmap/PTE lock is acquired while holding the tree lock or while waiting.
 */
#include <linux/err.h>
#include <linux/lockdep.h>
#include <linux/mm.h>
#include <linux/rbtree.h>
#include <linux/refcount.h>
#include <linux/sched.h>
#include <linux/slab.h>
#include <linux/wait.h>
#include <asm/exec_range.h>
#include <asm/processor.h>

struct flux_exec_node {
	struct rb_node node;
	struct flux_exec_span span;
	struct flux_exec_range *range;
};

struct flux_exec_range {
	struct mm_struct *mm;
	struct task_struct *owner;
	struct flux_exec_node nodes[2];
	unsigned int count;
	unsigned long scan_start;
	unsigned long scan_end;
	unsigned long sequence;
	bool provisional;
	refcount_t references;
	wait_queue_head_t wait;
};

/* Intervals are disjoint, so an ordinary ordered tree needs no augmentation. */
static struct flux_exec_node *
first_overlap(struct rb_root *root, unsigned long start, unsigned long last)
{
	struct rb_node *node = root->rb_node;
	struct flux_exec_node *found = NULL;

	while (node) {
		struct flux_exec_node *entry =
			rb_entry(node, struct flux_exec_node, node);

		if (entry->span.last < start) {
			node = node->rb_right;
		} else {
			found = entry;
			node = node->rb_left;
		}
	}
	return found && found->span.start <= last ? found : NULL;
}

static void insert_node(struct rb_root *root, struct flux_exec_node *entry)
{
	struct rb_node **link = &root->rb_node;
	struct rb_node *parent = NULL;

	while (*link) {
		struct flux_exec_node *other =
			rb_entry(*link, struct flux_exec_node, node);

		parent = *link;
		if (entry->span.start < other->span.start)
			link = &parent->rb_left;
		else
			link = &parent->rb_right;
	}
	rb_link_node(&entry->node, parent, link);
	rb_insert_color(&entry->node, root);
}

static void range_put(struct flux_exec_range *range)
{
	if (refcount_dec_and_test(&range->references))
		kfree(range);
}

struct flux_exec_range *
flux_exec_range_acquire(struct mm_struct *mm,
			const struct flux_exec_span *spans, unsigned int count)
{
	struct flux_exec_range *range;
	unsigned int i;

	lockdep_assert_not_held(&mm->mmap_lock);
	lockdep_assert_not_held(&mm->page_table_lock);
	if (WARN_ON_ONCE(!count || count > 2))
		return ERR_PTR(-EINVAL);
	if (current->thread.exec_range)
		return ERR_PTR(-EDEADLK);
	for (i = 0; i < count; i++) {
		if (spans[i].last < spans[i].start)
			return ERR_PTR(-EINVAL);
	}
	range = kzalloc(sizeof(*range), GFP_KERNEL);
	if (!range)
		return ERR_PTR(-ENOMEM);
	range->mm = mm;
	range->owner = current;
	range->count = count;
	refcount_set(&range->references, 1);
	init_waitqueue_head(&range->wait);
	for (i = 0; i < count; i++) {
		range->nodes[i].span = spans[i];
		range->nodes[i].range = range;
	}
	/* Merge a source/destination overlap before inserting either node. */
	if (count == 2 && spans[0].start <= spans[1].last &&
	    spans[1].start <= spans[0].last) {
		range->nodes[0].span.start =
			min(spans[0].start, spans[1].start);
		range->nodes[0].span.last = max(spans[0].last, spans[1].last);
		range->count = 1;
	}
	for (;;) {
		struct flux_exec_range *conflict = NULL;
		unsigned long sequence = 0;
		unsigned long flags;
		int error;

		spin_lock_irqsave(&mm->context.exec_range_lock, flags);
		for (i = 0; i < range->count; i++) {
			struct flux_exec_span *span = &range->nodes[i].span;
			struct flux_exec_node *entry;

			entry = first_overlap(&mm->context.exec_ranges,
					      span->start, span->last);
			if (entry) {
				conflict = entry->range;
				refcount_inc(&conflict->references);
				sequence = conflict->sequence;
				break;
			}
		}
		if (!conflict) {
			for (i = 0; i < range->count; i++)
				insert_node(&mm->context.exec_ranges,
					    &range->nodes[i]);
			current->thread.exec_range = range;
		}
		spin_unlock_irqrestore(&mm->context.exec_range_lock, flags);
		if (!conflict)
			return range;
		error = wait_event_killable(conflict->wait,
					    READ_ONCE(conflict->sequence) !=
						    sequence);
		range_put(conflict);
		if (error) {
			range_put(range);
			return ERR_PTR(error);
		}
	}
}

void flux_exec_range_narrow(struct flux_exec_range *range, unsigned long start,
			    unsigned long last)
{
	struct mm_struct *mm = range->mm;
	unsigned long flags;

	BUG_ON(range->owner != current || range->count != 1 || last < start ||
	       start < range->nodes[0].span.start ||
	       last > range->nodes[0].span.last);
	spin_lock_irqsave(&mm->context.exec_range_lock, flags);
	rb_erase(&range->nodes[0].node, &mm->context.exec_ranges);
	range->nodes[0].span = (struct flux_exec_span){ start, last };
	insert_node(&mm->context.exec_ranges, &range->nodes[0]);
	WRITE_ONCE(range->sequence, range->sequence + 1);
	spin_unlock_irqrestore(&mm->context.exec_range_lock, flags);
	/* Waiters outside the selected mmap interval can now proceed. */
	wake_up_all(&range->wait);
}

void flux_exec_range_publish(struct flux_exec_range *range, unsigned long start,
			     unsigned long end)
{
	unsigned long flags;
	unsigned int i;
	bool contained = !start && !end;

	BUG_ON(range->owner != current);
	for (i = 0; i < range->count; i++) {
		if (end > start && start >= range->nodes[i].span.start &&
		    end - 1 <= range->nodes[i].span.last)
			contained = true;
	}
	BUG_ON(!contained);
	spin_lock_irqsave(&range->mm->context.exec_range_lock, flags);
	range->scan_start = start;
	range->scan_end = end;
	WRITE_ONCE(range->sequence, range->sequence + 1);
	spin_unlock_irqrestore(&range->mm->context.exec_range_lock, flags);
	wake_up_all(&range->wait);
}

void flux_exec_range_prepare_mmap(struct flux_exec_range *range)
{
	BUG_ON(range->owner != current || range->count != 1);
	range->provisional = true;
}

void flux_exec_range_mmap_selected(unsigned long address, unsigned long bytes)
{
	struct flux_exec_range *range = current->thread.exec_range;

	if (!range || !range->provisional)
		return;
	BUG_ON(!bytes || address > ULONG_MAX - (bytes - 1));
	range->provisional = false;
	flux_exec_range_narrow(range, address, address + bytes - 1);
}

void flux_exec_range_release(struct flux_exec_range *range)
{
	struct mm_struct *mm = range->mm;
	unsigned long flags;
	unsigned int i;

	BUG_ON(range->owner != current);
	spin_lock_irqsave(&mm->context.exec_range_lock, flags);
	for (i = 0; i < range->count; i++)
		rb_erase(&range->nodes[i].node, &mm->context.exec_ranges);
	current->thread.exec_range = NULL;
	WRITE_ONCE(range->sequence, range->sequence + 1);
	spin_unlock_irqrestore(&mm->context.exec_range_lock, flags);
	wake_up_all(&range->wait);
	range_put(range);
}

bool flux_rewrite_range_busy(struct mm_struct *mm, unsigned long start,
			     unsigned long end)
{
	struct flux_exec_node *entry;
	unsigned long flags;
	bool found = false;

	if (end <= start)
		return false;
	spin_lock_irqsave(&mm->context.exec_range_lock, flags);
	entry = first_overlap(&mm->context.exec_ranges, start, end - 1);
	while (entry && entry->span.start < end) {
		struct flux_exec_range *range = entry->range;
		struct rb_node *next;

		if (start < range->scan_end && end > range->scan_start) {
			found = true;
			break;
		}
		next = rb_next(&entry->node);
		entry = next ? rb_entry(next, struct flux_exec_node, node) :
			       NULL;
	}
	spin_unlock_irqrestore(&mm->context.exec_range_lock, flags);
	return found;
}

bool flux_exec_range_wait(struct mm_struct *mm, unsigned long address)
{
	bool waited = false;

	lockdep_assert_not_held(&mm->mmap_lock);
	lockdep_assert_not_held(&mm->page_table_lock);
	for (;;) {
		struct flux_exec_node *entry;
		struct flux_exec_range *range = NULL;
		unsigned long sequence = 0;
		unsigned long flags;
		int error;

		spin_lock_irqsave(&mm->context.exec_range_lock, flags);
		entry = first_overlap(&mm->context.exec_ranges, address,
				      address);
		if (entry && entry->range->owner != current &&
		    address >= entry->range->scan_start &&
		    address < entry->range->scan_end) {
			range = entry->range;
			refcount_inc(&range->references);
			sequence = range->sequence;
		}
		spin_unlock_irqrestore(&mm->context.exec_range_lock, flags);
		if (!range)
			return waited;
		waited = true;
		error = wait_event_killable(
			range->wait, READ_ONCE(range->sequence) != sequence);
		range_put(range);
		/* Fatal signals are handled by the normal trap exit. */
		if (error)
			return true;
	}
}

int flux_exec_fork_begin(struct mm_struct *mm)
{
	struct flux_exec_span span = { 0, TASK_SIZE - 1 };
	struct flux_exec_range *range;

	if (!IS_ENABLED(CONFIG_GFLUX_RISCV_MPK))
		return 0;
	range = flux_exec_range_acquire(mm, &span, 1);
	return IS_ERR(range) ? PTR_ERR(range) : 0;
}

void flux_exec_fork_end(struct mm_struct *mm)
{
	struct flux_exec_range *range = current->thread.exec_range;

	if (!IS_ENABLED(CONFIG_GFLUX_RISCV_MPK))
		return;
	if (!range)
		return;
	BUG_ON(range->mm != mm);
	flux_exec_range_release(range);
}
