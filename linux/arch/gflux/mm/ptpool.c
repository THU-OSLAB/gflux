// SPDX-License-Identifier: GPL-2.0
/* Instance-owned hardware tables. These pages never enter the buddy allocator. */
#include <linux/bitmap.h>
#include <linux/memblock.h>
#include <linux/mm.h>
#include <linux/rcupdate.h>
#include <linux/spinlock.h>

#include <asm/aspace.h>
#include <asm/check.h>
#include <asm/ptpool.h>
#include <asm/return.h>
#include <asm/mm_probe.h>

#include <uapi/gflux/boot.h>

struct pt_slot {
	struct mm_struct *owner;
	unsigned long address;
	u64 generation;
	u32 links;
	/* Present child-table links, not huge leaves. Protected by pool_lock;
	 * a zero count proves relocation has no descendant metadata to update.
	 * Borrowed root template entries are not private links and are not counted.
	 */
	u16 children;
	u8 level;
	/* Free pool pages contain no live entries; roots scrub borrowed slots
	 * before becoming clean. Fresh reserve pages still require zeroing.
	 */
	bool clean;
};
static_assert(sizeof(struct pt_slot) == 32); /* Use existing metadata padding. */

static unsigned long pool_start, pool_size, pool_pages, bootstrap_pages;
static unsigned long *allocated;
static struct pt_slot *slots;
static DEFINE_RAW_SPINLOCK(pool_lock);

void __init gflux_pt_boot_info(const struct gflux_boot_info *boot)
{
	pool_start = boot->pt_start;
	pool_size = boot->pt_size;
	bootstrap_pages = boot->pt_bootstrap_pages;
	BUG_ON(!PAGE_ALIGNED(pool_start) || !PAGE_ALIGNED(pool_size) ||
	       !pool_size || pool_start < boot->memory_start ||
	       pool_start + pool_size < pool_start ||
	       pool_start + pool_size > boot->memory_start + boot->memory_size);
	pool_pages = pool_size >> PAGE_SHIFT;
	BUG_ON(bootstrap_pages < 1 + ((VMALLOC_END - VMALLOC_START) >> PGDIR_SHIFT) ||
	       bootstrap_pages >= pool_pages);
}

bool gflux_pt_frame(unsigned long physical)
{
	return physical >= pool_start && physical - pool_start < pool_size;
}

bool gflux_pt_overlaps(unsigned long physical, unsigned long size)
{
	return size && physical < pool_start + pool_size &&
		(physical >= pool_start || size > pool_start - physical);
}

void __init gflux_pt_reserve(void)
{
	BUG_ON(pool_start < memory_start || pool_start + pool_size > memory_end);
	BUG_ON(memblock_reserve(pool_start, pool_size));
	allocated = memblock_alloc(BITS_TO_LONGS(pool_pages) * sizeof(long), sizeof(long));
	slots = memblock_alloc(pool_pages * sizeof(*slots), __alignof__(*slots));
	BUG_ON(!allocated || !slots);
}

static struct pt_slot *table_slot(void *table)
{
	unsigned long physical = __pa(table);

	GFLUX_BUG_ON(!gflux_pt_frame(physical));
	return &slots[(physical - pool_start) >> PAGE_SHIFT];
}

static void __init register_boot_table(unsigned long physical, unsigned int level,
				       unsigned long address)
{
	unsigned long i, index = (physical - pool_start) >> PAGE_SHIFT;
	unsigned long *table = __va(physical);

	BUG_ON(!gflux_pt_frame(physical) || index >= bootstrap_pages ||
	       test_bit(index, allocated));
	__set_bit(index, allocated);
	slots[index] = (struct pt_slot) {
		.owner = &init_mm, .generation = 1, .address = address,
		.level = level, .links = level == 4 ? 0 : 1,
	};
	if (level == 1)
		return;
	for (i = level == 4 ? USER_PTRS_PER_PGD : 0;
	     i < (level == 4 ? 256 : PTRS_PER_PTE); i++) {
		unsigned long entry = READ_ONCE(table[i]);

		if ((entry & _PAGE_PRESENT) && !(entry & _PAGE_PSE)) {
			slots[index].children++;
			register_boot_table(entry & GFLUX_PFN_MASK, level - 1,
				address + (i << (PAGE_SHIFT + 9 * (level - 1))));
		}
	}
}

void __init gflux_pt_init(void)
{
	register_boot_table(pool_start, 4, 0);
	BUG_ON(bitmap_weight(allocated, pool_pages) != bootstrap_pages);
	init_mm.pgd = __va(pool_start);
	BUG_ON(gflux_aspace_init(&init_mm));
	BUG_ON(gflux_aspace_switch(&init_mm));
	pr_info("gflux native PT pool: %lu pages, root=%lx, bootstrap=%lu\n",
		pool_pages, pool_start, bootstrap_pages);
}

void *gflux_pt_alloc(struct mm_struct *mm, unsigned int level)
{
	u64 stamp = gflux_mm_probe_parent_begin();
	unsigned long flags, index;
	void *table;
	bool clean;

	GFLUX_BUG_ON(level < 1 || level > 4 || !mm);
	raw_spin_lock_irqsave(&pool_lock, flags);
	index = find_first_zero_bit(allocated, pool_pages);
	if (index == pool_pages) {
		raw_spin_unlock_irqrestore(&pool_lock, flags);
		gflux_mm_probe_end(GFLUX_MM_PARENT_PT_ALLOC, stamp);
		return NULL;
	}
	__set_bit(index, allocated);
	clean = slots[index].clean;
	slots[index].clean = false;
	slots[index].owner = mm;
	slots[index].generation++;
	slots[index].level = level;
	slots[index].links = 0;
	slots[index].children = 0;
	slots[index].address = 0;
	raw_spin_unlock_irqrestore(&pool_lock, flags);
	table = __va(pool_start + index * PAGE_SIZE);
	if (!clean)
		clear_page(table);
	if (IS_ENABLED(CONFIG_GFLUX_SELFTEST) || IS_ENABLED(CONFIG_DEBUG_VM)) {
		unsigned long i;

		for (i = 0; i < PTRS_PER_PTE; i++)
			BUG_ON(READ_ONCE(((unsigned long *)table)[i]));
	}
	gflux_mm_probe_table_alloc(level);
	gflux_mm_probe_end(GFLUX_MM_PARENT_PT_ALLOC, stamp);
	return table;
}

void *gflux_pt_alloc_reclaim(struct mm_struct *mm, unsigned int level)
{
	void *table;

	/* Only for normal, sleepable GFP_PGTABLE_{USER,KERNEL} allocation sites.
	 * R0's TLB IPIs do not wait for R3 software IRQ-off page-table walkers,
	 * so MMU_GATHER_RCU_TABLE_FREE must remain enabled. Its unlinked tables
	 * can fill this bounded reserve before their callbacks run. Wait for
	 * those callbacks, not just a grace period, then retry once. The pool
	 * lock is never held here; callbacks only take it to return pages.
	 * Raw/IRQ-off callers keep the fallible non-sleeping allocator above.
	 */
	might_sleep();
	table = gflux_pt_alloc(mm, level);
	if (table)
		return table;
	rcu_barrier();
	table = gflux_pt_alloc(mm, level);
	pr_info_ratelimited("gflux native PT reclaim: level=%u recovered=%u\n",
			    level, !!table);
	return table;
}

void gflux_pt_free(void *table)
{
	unsigned long flags, i, index = (__pa(table) - pool_start) >> PAGE_SHIFT;
	struct pt_slot *slot = table_slot(table);

	GFLUX_BUG_ON(!PAGE_ALIGNED(table));
	raw_spin_lock_irqsave(&pool_lock, flags);
	BUG_ON(index < bootstrap_pages || !test_bit(index, allocated) || slot->links || slot->children);
	/* A root may retain immutable borrowed kernel slots, never private
	 * child-table links. Lower directories must have been unlinked first.
	 */
	if (IS_ENABLED(CONFIG_GFLUX_SELFTEST) || IS_ENABLED(CONFIG_DEBUG_VM))
		for (i = 0; i < (slot->level == 4 ? USER_PTRS_PER_PGD : PTRS_PER_PTE); i++)
			BUG_ON(READ_ONCE(((unsigned long *)table)[i]));
	/* Generic unmap and private-return retirement clear every owned leaf
	 * before table retirement. RCU/TLB completion excludes later writers.
	 * Only roots retain borrowed template entries; remove those before a
	 * page can be recycled at a different table level.
	 */
	if (slot->level == 4)
		memset((unsigned long *)table + USER_PTRS_PER_PGD, 0,
		       (PTRS_PER_PTE - USER_PTRS_PER_PGD) * sizeof(unsigned long));
	slot->clean = true;
	slot->owner = NULL;
	slot->level = 0;
	__clear_bit(index, allocated);
	raw_spin_unlock_irqrestore(&pool_lock, flags);
}

static void relocate_table(unsigned long physical, unsigned int level,
			   unsigned long address, struct mm_struct *owner)
{
	struct pt_slot *slot = table_slot(__va(physical));
	unsigned long i, *table = __va(physical);
	u64 stamp;

	GFLUX_BUG_ON(slot->owner != owner || slot->level != level);
	slot->address = address;
	if (level == 1 || !slot->children)
		return;
	stamp = gflux_mm_probe_parent_begin();
	for (i = 0; i < PTRS_PER_PTE; i++) {
		unsigned long entry = READ_ONCE(table[i]);

		if ((entry & _PAGE_PRESENT) && !(entry & _PAGE_PSE))
			relocate_table(entry & GFLUX_PFN_MASK, level - 1,
				address + (i << (PAGE_SHIFT + 9 * (level - 1))), owner);
	}
	gflux_mm_probe_end(GFLUX_MM_PARENT_PT_RELOCATE, stamp);
}

/* Directory publication owns the only links to private tables. Kernel
 * vmalloc top-level entries are immutable shared links in every process root.
 * The pool lock protects metadata, not leaf updates or Linux MM policy.
 */
unsigned long gflux_pt_link(void *pointer, unsigned long entry, unsigned int level)
{
	u64 stamp = gflux_mm_probe_parent_begin();
	struct pt_slot *parent = table_slot(pointer), *child;
	unsigned long flags, old, address;
	unsigned long *slot = pointer;
	bool leaf = level == 2 && (entry & _PAGE_PSE) && pte_present(__pte(entry));

	address = parent->address +
		(((unsigned long)pointer & ~PAGE_MASK) / sizeof(long) <<
		 (PAGE_SHIFT + 9 * (level - 1)));
	BUG_ON(level == 4 && address >= TASK_SIZE &&
	       !(address >= GFLUX_RETURN_BASE && address < GFLUX_RETURN_END &&
		 parent->owner != &init_mm) &&
	       (parent->owner != &init_mm || address < VMALLOC_START || address >= VMALLOC_END));
	if (leaf) {
		unsigned long physical = entry & GFLUX_PFN_MASK;

		BUG_ON(physical & ~PMD_MASK);
		BUG_ON(physical < memory_start || physical + PMD_SIZE > memory_end ||
		       gflux_pt_overlaps(physical, PMD_SIZE));
		entry = pte_val(gflux_prepare_pte(parent->owner, address,
				__pte(READ_ONCE(*slot)), __pte(entry)));
	}

	raw_spin_lock_irqsave(&pool_lock, flags);
	GFLUX_BUG_ON(parent->level != level || !parent->owner);
	old = READ_ONCE(*slot);
	if (old == entry)
		goto out;
	if ((entry & _PAGE_PRESENT) && !leaf) {
		GFLUX_BUG_ON((entry & ~GFLUX_PFN_MASK) != _PAGE_TABLE);
		child = table_slot(__va(entry & GFLUX_PFN_MASK));
		GFLUX_BUG_ON(child->level + 1 != level || child->owner != parent->owner);
		BUG_ON(child->links);
		child->links++;
		parent->children++;
		gflux_mm_probe_table_link(level - 1, address);
		relocate_table(entry & GFLUX_PFN_MASK, level - 1, address, parent->owner);
	}
	/* x86 aligned stores publish an initialized child after earlier writes. */
	smp_wmb();
	if (leaf && (old & _PAGE_PRESENT) && !((old ^ entry) & GFLUX_PFN_MASK)) {
		unsigned long next;

		do {
			next = entry | (old & (_PAGE_ACCESSED | _PAGE_DIRTY));
		} while (!try_cmpxchg(slot, &old, next));
	} else {
		old = xchg(slot, entry);
	}
	if ((old & _PAGE_PRESENT) && !(level == 2 && (old & _PAGE_PSE))) {
		child = table_slot(__va(old & GFLUX_PFN_MASK));
		BUG_ON(!child->links || !parent->children);
		child->links--;
		parent->children--;
	}
	/* A table-to-table replacement may transiently add one before removing
	 * its old link, all under pool_lock. Check the settled count.
	 */
	GFLUX_BUG_ON(parent->children > PTRS_PER_PTE);
out:
	raw_spin_unlock_irqrestore(&pool_lock, flags);
	gflux_mm_probe_end(GFLUX_MM_PARENT_PT_LINK, stamp);
	return old;
}

unsigned long gflux_pt_exchange(void *slot, unsigned long entry)
{
	if (table_slot(slot)->level == 2)
		return gflux_pt_link(slot, entry, 2);
	GFLUX_BUG_ON(table_slot(slot)->level != 1);
	return xchg((unsigned long *)slot, entry);
}

#if defined(CONFIG_GFLUX_SELFTEST) || defined(CONFIG_DEBUG_VM)
void gflux_pt_check_mapping(struct mm_struct *mm, unsigned long addr,
			    void *ptep, unsigned int nr)
{
	struct pt_slot *slot = table_slot(ptep);
	unsigned long index = ((unsigned long)ptep & ~PAGE_MASK) / sizeof(long);
	unsigned int shift = slot->level == 2 ? PMD_SHIFT : PAGE_SHIFT;

	BUG_ON(!nr || nr > PTRS_PER_PTE - index || slot->owner != mm ||
	       (slot->level != 1 && slot->level != 2));
	if (slot->links)
		BUG_ON(addr != slot->address + (index << shift));
}
#endif

/* Called after the final mmdrop and an RCU barrier by the lifecycle test. */
void gflux_pt_assert_reclaimed(struct mm_struct *mm)
{
	unsigned long flags, i;

	raw_spin_lock_irqsave(&pool_lock, flags);
	for (i = 0; i < pool_pages; i++)
		BUG_ON(slots[i].owner == mm);
	raw_spin_unlock_irqrestore(&pool_lock, flags);
}

#ifdef CONFIG_GFLUX_SELFTEST
#include "../../../../tests/libos/ptpool.c"

#endif
