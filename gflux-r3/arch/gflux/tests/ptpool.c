// SPDX-License-Identifier: GPL-2.0
/* Included only in the tested translation unit: no production test exports. */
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
	local_irq_restore(flags);
	pr_info("gflux native PT reserve test passed: exhausted=%lu fallible_alloc=1 unlinked_reclaimed=1\n", count);
	return 0;
}
late_initcall(ptpool_exhaustion_test);
