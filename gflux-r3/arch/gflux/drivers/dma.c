// SPDX-License-Identifier: GPL-2.0
/*
 * Coherent x86 guest RAM, identity GPA DMA, one fixed R3-owned extent.
 * This is lifetime enforcement for trusted Linux drivers, not an IOMMU.
 * No per-page R0 registration, bounce buffer, or extra protection key.
 * Drivers retain slab objects and call unmap only after completion/reset;
 * page references alone cannot prevent reuse of an individual slab object.
 */
#include <linux/dma-map-ops.h>
#include <linux/init.h>
#include <linux/mm.h>
#include <linux/overflow.h>
#include <linux/pci.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/virtio.h>
#include <linux/virtio_anchor.h>
#include <linux/virtio_ids.h>
#include <asm/ptpool.h>

static atomic_t *page_pins;
static atomic_long_t pinned_pages = ATOMIC_LONG_INIT(0);
static atomic_long_t map_calls = ATOMIC_LONG_INIT(0);
static atomic_long_t unmap_calls = ATOMIC_LONG_INIT(0);

static int dma_stats_show(struct seq_file *seq, void *unused)
{
	seq_printf(seq, "pinned_page_refs %ld\nmap_calls %ld\nunmap_calls %ld\n",
		atomic_long_read(&pinned_pages), atomic_long_read(&map_calls),
		atomic_long_read(&unmap_calls));
	return 0;
}

static bool dma_range(phys_addr_t address, size_t size, u64 mask)
{
	phys_addr_t end;

	return page_pins && size && !check_add_overflow(address, size - 1, &end) &&
		address >= memory_start && end < memory_end && end <= mask &&
		!gflux_pt_overlaps(address, size);
}

static atomic_t *pin_slot(unsigned long pfn)
{
	return &page_pins[pfn - PFN_DOWN(memory_start)];
}

static void unpin_range(phys_addr_t address, size_t size)
{
	unsigned long pfn, last = PFN_DOWN(address + size - 1);

	for (pfn = PFN_DOWN(address); pfn <= last; pfn++) {
		/* A missing pin is a driver lifetime bug: never drop another ref. */
		BUG_ON(atomic_dec_return(pin_slot(pfn)) < 0);
		atomic_long_dec(&pinned_pages);
		put_page(pfn_to_page(pfn));
	}
}

static bool pin_range(phys_addr_t address, size_t size, u64 mask)
{
	unsigned long first = PFN_DOWN(address), pfn, last;

	if (!dma_range(address, size, mask))
		return false;
	last = PFN_DOWN(address + size - 1);
	for (pfn = first; pfn <= last; pfn++) {
		struct page *page = pfn_to_page(pfn);
		struct page *head = compound_head(page);

		/* Unlike get_page()/put_page(), get_page_unless_zero() does not
		 * normalize compound tails. SLUB and page-cache SGs may start on
		 * a tail whose own refcount is zero; pin its head, once per PFN.
		 */
		if (PageReserved(head) || !get_page_unless_zero(head))
			goto undo;
		atomic_inc(pin_slot(pfn));
		atomic_long_inc(&pinned_pages);
	}
	return true;
undo:
	if (pfn != first)
		unpin_range(PFN_PHYS(first), (pfn - first) << PAGE_SHIFT);
	return false;
}

static dma_addr_t gflux_dma_map_page(struct device *dev, struct page *page,
		unsigned long offset, size_t size, enum dma_data_direction dir,
		unsigned long attrs)
{
	phys_addr_t address;

	if (check_add_overflow((phys_addr_t)page_to_phys(page), offset, &address) ||
	    !pin_range(address, size, dma_get_mask(dev)))
		return DMA_MAPPING_ERROR;
	atomic_long_inc(&map_calls);
	return address;
}

static void gflux_dma_unmap_page(struct device *dev, dma_addr_t address,
		size_t size, enum dma_data_direction dir, unsigned long attrs)
{
	BUG_ON(!dma_range(address, size, U64_MAX));
	unpin_range(address, size);
	atomic_long_inc(&unmap_calls);
}

static int gflux_dma_map_sg(struct device *dev, struct scatterlist *sgl,
		int nents, enum dma_data_direction dir, unsigned long attrs)
{
	struct scatterlist *sg;
	int i, mapped;

	for_each_sg(sgl, sg, nents, i) {
		sg_dma_address(sg) = gflux_dma_map_page(dev, sg_page(sg),
				sg->offset, sg->length, dir, attrs);
		if (sg_dma_address(sg) == DMA_MAPPING_ERROR)
			goto undo;
		sg_dma_len(sg) = sg->length;
	}
	return nents;
undo:
	mapped = i;
	for_each_sg(sgl, sg, mapped, i)
		gflux_dma_unmap_page(dev, sg_dma_address(sg), sg_dma_len(sg), dir, attrs);
	return -EIO;
}

static void gflux_dma_unmap_sg(struct device *dev, struct scatterlist *sgl,
		int nents, enum dma_data_direction dir, unsigned long attrs)
{
	struct scatterlist *sg;
	int i;

	for_each_sg(sgl, sg, nents, i)
		gflux_dma_unmap_page(dev, sg_dma_address(sg), sg_dma_len(sg), dir, attrs);
}

static void *gflux_dma_alloc(struct device *dev, size_t size,
		dma_addr_t *handle, gfp_t gfp, unsigned long attrs)
{
	void *buffer;
	size_t aligned;

	*handle = DMA_MAPPING_ERROR;
	if (!size || check_add_overflow(size, PAGE_SIZE - 1, &aligned) ||
	    (attrs & DMA_ATTR_NO_KERNEL_MAPPING))
		return NULL;
	aligned &= PAGE_MASK;
	buffer = alloc_pages_exact(aligned, gfp | __GFP_ZERO);
	if (!buffer)
		return NULL;
	if (!pin_range(__pa(buffer), aligned, dev->coherent_dma_mask)) {
		free_pages_exact(buffer, aligned);
		return NULL;
	}
	*handle = __pa(buffer);
	return buffer;
}

static void gflux_dma_free(struct device *dev, size_t size, void *buffer,
		dma_addr_t handle, unsigned long attrs)
{
	BUG_ON(!size || size > SIZE_MAX - (PAGE_SIZE - 1) || __pa(buffer) != handle);
	size = PAGE_ALIGN(size);
	BUG_ON(!dma_range(handle, size, U64_MAX));
	unpin_range(handle, size);
	free_pages_exact(buffer, size);
}

static int gflux_dma_supported(struct device *dev, u64 mask)
{
	return mask >= memory_end - 1;
}

static u64 gflux_dma_required_mask(struct device *dev)
{
	return DMA_BIT_MASK(fls64(memory_end - 1));
}

const struct dma_map_ops gflux_dma_ops = {
	.alloc = gflux_dma_alloc,
	.free = gflux_dma_free,
	.map_page = gflux_dma_map_page,
	.unmap_page = gflux_dma_unmap_page,
	.map_sg = gflux_dma_map_sg,
	.unmap_sg = gflux_dma_unmap_sg,
	.dma_supported = gflux_dma_supported,
	.get_required_mask = gflux_dma_required_mask,
};

#ifdef CONFIG_VIRTIO_ANCHOR
static bool gflux_virtio_dma(const struct virtio_device *vdev)
{
	/* PCI enumeration contains only R0-authorized endpoints. */
	return dev_is_pci(vdev->dev.parent) && vdev->id.device == VIRTIO_ID_FS;
}
#endif

#ifdef CONFIG_GFLUX_SELFTEST
#include "../../../../tests/kernel/dma.c"
#endif

static int __init gflux_dma_init(void)
{
	page_pins = kcalloc((memory_end - memory_start) >> PAGE_SHIFT,
			    sizeof(*page_pins), GFP_KERNEL);
	if (!page_pins)
		panic("gflux: cannot allocate DMA lifetime ledger");
#ifdef CONFIG_GFLUX_SELFTEST
	gflux_dma_selftest();
#endif
#ifdef CONFIG_VIRTIO_ANCHOR
	virtio_set_dma_api_cb(gflux_virtio_dma);
#endif
	pr_info("gflux DMA: local page pins, identity GPA, no IOMMU isolation\n");
	return 0;
}
/* Before PCI enumeration and virtio driver probing. */
arch_initcall(gflux_dma_init);

static int __init gflux_dma_stats_init(void)
{
	if (!IS_ENABLED(CONFIG_PROC_FS))
		return 0;
	return proc_create_single("gflux_dma", 0444, NULL, dma_stats_show) ? 0 : -ENOMEM;
}
fs_initcall(gflux_dma_stats_init);
