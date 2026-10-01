// SPDX-License-Identifier: GPL-2.0
/* Included only in the tested translation unit: no production test exports. */
#include <asm/pgalloc.h>

static int __init ptpool_exhaustion_test(void)
{
	void *head = NULL, *table;
	unsigned long flags, count = 0, baseline;

	/* These unlinked PTE pages need no fence and no ptdesc constructor.
	 * Keep IRQ-driven scheduling out of the deliberate exhaustion interval.
	 */
	local_irq_save(flags);
	baseline = bitmap_weight(allocated, pool_pages);
	while ((table = gflux_pt_alloc(&init_mm, 1))) {
		*(void **)table = head;
		head = table;
		count++;
	}
	BUG_ON(count + baseline != pool_pages || gflux_pt_alloc(&init_mm, 1));
	while (head) {
		table = head;
		head = *(void **)table;
		*(void **)table = NULL;
		gflux_pt_free(table);
	}
	BUG_ON(bitmap_weight(allocated, pool_pages) != baseline);
	/* Every free reserve page has now been allocated and returned empty.
	 * Exercise clean reuse, including a root returned as a leaf page.
	 */
	table = gflux_pt_alloc(&init_mm, 4);
	BUG_ON(!table);
	((unsigned long *)table)[USER_PTRS_PER_PGD] = __pa(init_mm.pgd) | _PAGE_TABLE;
	gflux_pt_free(table);
	table = gflux_pt_alloc(&init_mm, 1);
	BUG_ON(!table);
	for (unsigned long i = 0; i < PTRS_PER_PTE; i++)
		BUG_ON(((unsigned long *)table)[i]);
	gflux_pt_free(table);
	BUG_ON(bitmap_weight(allocated, pool_pages) != baseline);
	local_irq_restore(flags);
	pr_info("gflux clean PT recycle passed: zero_leaf=1 root_template_scrub=1\n");
	pr_info("gflux native PT reserve test passed: exhausted=%lu fallible_alloc=1 unlinked_reclaimed=1\n", count);
	return 0;
}
late_initcall(ptpool_exhaustion_test);

static int __init ptpool_relocation_test(void)
{
	unsigned long *root = gflux_pt_alloc(&init_mm, 4);
	unsigned long *pud = gflux_pt_alloc(&init_mm, 3);
	unsigned long *pmd = gflux_pt_alloc(&init_mm, 2);
	unsigned long *pte = gflux_pt_alloc(&init_mm, 1);
	unsigned long *replacement = gflux_pt_alloc(&init_mm, 3);
	unsigned long expected = PGDIR_SIZE + 2 * PUD_SIZE + 3 * PMD_SIZE;
	pmd_t temporary;

	BUG_ON(!root || !pud || !pmd || !pte || !replacement);
	gflux_pmd_populate(&temporary, __pa(pte));
	BUG_ON(pmd_val(temporary) != (__pa(pte) | _PAGE_TABLE) ||
	       table_slot(pte)->links || table_slot(pmd)->children);
	BUG_ON(pte_offset_kernel(&temporary, 4 * PAGE_SIZE) != (pte_t *)pte + 4);
	/* This scratch root is never registered/loaded by hardware. Exercise
	 * empty linking, populated-subtree movement and replacement without
	 * inventing any relaxation of live-table TLB/RCU retirement.
	 */
	gflux_pmd_populate((pmd_t *)pmd + 3, __pa(pte));
	BUG_ON(table_slot(pte)->links != 1 || table_slot(pmd)->children != 1);
	gflux_pmd_populate(&temporary, __pa(pte));
	BUG_ON(table_slot(pte)->links != 1 || table_slot(pmd)->children != 1);
	gflux_pt_link(pud + 2, __pa(pmd) | _PAGE_TABLE, 3);
	gflux_pt_link(root, __pa(pud) | _PAGE_TABLE, 4);
	BUG_ON(table_slot(root)->children != 1 || table_slot(pud)->children != 1 ||
	       table_slot(pmd)->children != 1 || table_slot(pte)->children);
	gflux_pt_link(root, 0, 4);
	gflux_pt_link(root + 1, __pa(pud) | _PAGE_TABLE, 4);
	BUG_ON(table_slot(pte)->address != expected);
	gflux_pt_check_mapping(&init_mm, expected + 4 * PAGE_SIZE, pte + 4, 1);
	gflux_pt_link(root + 1, __pa(replacement) | _PAGE_TABLE, 4);
	BUG_ON(table_slot(root)->children != 1 || table_slot(pud)->links ||
	       table_slot(replacement)->links != 1);
	gflux_pt_link(root + 1, 0, 4);
	gflux_pt_link(pud + 2, 0, 3);
	gflux_pt_link(pmd + 3, 0, 2);
	gflux_pt_free(replacement); gflux_pt_free(pte); gflux_pt_free(pmd);
	gflux_pt_free(pud); gflux_pt_free(root);
	pr_info("gflux PT relocation passed: empty=1 populated_move=1 replace=1 child_counts=1\n");
	pr_info("gflux temporary PMD passed: value_only=1 publish_once=1\n");
	return 0;
}
late_initcall(ptpool_relocation_test);
