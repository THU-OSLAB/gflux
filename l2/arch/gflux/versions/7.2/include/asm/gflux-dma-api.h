/* SPDX-License-Identifier: GPL-2.0 */
static dma_addr_t gflux_dma_map_phys(struct device *dev, phys_addr_t address,
		size_t size, enum dma_data_direction dir, unsigned long attrs)
{
	if (!pin_range(address, size, dma_get_mask(dev)))
		return DMA_MAPPING_ERROR;
	atomic_long_inc(&map_calls);
	return address;
}

#define GFLUX_DMA_MAP_OPS \
	.map_phys = gflux_dma_map_phys, \
	.unmap_phys = gflux_dma_unmap_page,
