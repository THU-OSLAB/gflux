/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_GFLUX_DMA_MAPPING_H
#define _ASM_GFLUX_DMA_MAPPING_H

struct dma_map_ops;
extern const struct dma_map_ops gflux_dma_ops;

static inline const struct dma_map_ops *get_arch_dma_ops(void)
{
	return &gflux_dma_ops;
}

#endif
