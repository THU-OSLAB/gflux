// SPDX-License-Identifier: GPL-2.0
/* Included only in the tested translation unit: private-state coverage. */
static void __init gflux_dma_selftest(void)
{
	u64 mask = DMA_BIT_MASK(64);
	struct device dev = { .dma_mask = &mask, .coherent_dma_mask = mask };
	struct page *page = alloc_page(GFP_KERNEL);
	struct page *compound;
	struct scatterlist sg[2];
	dma_addr_t handle;
	void *buffer;
	int refs;

	BUG_ON(!page);
	refs = page_ref_count(page);
	BUG_ON(!pin_range(page_to_phys(page) + 7, PAGE_SIZE - 7, mask));
	BUG_ON(page_ref_count(page) != refs + 1);
	unpin_range(page_to_phys(page) + 7, PAGE_SIZE - 7);
	BUG_ON(page_ref_count(page) != refs || atomic_long_read(&pinned_pages));
	BUG_ON(pin_range(page_to_phys(page), 0, mask));
	BUG_ON(pin_range(U64_MAX - 1, PAGE_SIZE, mask));
	BUG_ON(pin_range(memory_start - PAGE_SIZE, PAGE_SIZE, mask));
	BUG_ON(pin_range(memory_end, PAGE_SIZE, mask));
	BUG_ON(pin_range(__pa(init_mm.pgd), PAGE_SIZE, mask));
	BUG_ON(pin_range(page_to_phys(page), PAGE_SIZE, page_to_phys(page)));
	sg_init_table(sg, ARRAY_SIZE(sg));
	sg_set_page(&sg[0], page, PAGE_SIZE, 0);
	/* The second invalid element must unwind the first element's pin. */
	sg_set_page(&sg[1], page, 0, 0);
	BUG_ON(gflux_dma_map_sg(&dev, sg, ARRAY_SIZE(sg), DMA_TO_DEVICE, 0) != -EIO);
	BUG_ON(page_ref_count(page) != refs || atomic_long_read(&pinned_pages));
	__free_page(page);
	compound = alloc_pages(GFP_KERNEL | __GFP_COMP, 2);
	BUG_ON(!compound || !PageTail(compound + 1));
	refs = page_ref_count(compound);
	BUG_ON(!pin_range(page_to_phys(compound + 1) + 7, PAGE_SIZE, mask));
	BUG_ON(page_ref_count(compound) != refs + 2);
	unpin_range(page_to_phys(compound + 1) + 7, PAGE_SIZE);
	BUG_ON(page_ref_count(compound) != refs || atomic_long_read(&pinned_pages));
	__free_pages(compound, 2);
	buffer = gflux_dma_alloc(&dev, PAGE_SIZE + 1, &handle, GFP_KERNEL, 0);
	BUG_ON(!buffer || atomic_long_read(&pinned_pages) != 2);
	gflux_dma_free(&dev, PAGE_SIZE + 1, buffer, handle, 0);
	BUG_ON(atomic_long_read(&pinned_pages));
	pr_info("gflux DMA lifetime passed: page_ref=1 compound_tail=1 range_reject=1 pt_reject=1 sg_rollback=1 ring_pin=1 balance=0\n");
}
