/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_GFLUX_IO_H
#define _ASM_GFLUX_IO_H

#include <linux/types.h>

/* No device/MMIO capabilities are granted to R3 yet. A Linux driver must
 * observe mapping failure, not a host callback or an unchecked physical VA.
 */
#define ioremap ioremap
static inline void __iomem *ioremap(phys_addr_t offset, size_t size)
{
	return NULL;
}

static inline void __iounmap(void __iomem *addr)
{
}
#define iounmap __iounmap

#define ARCH_HAS_VALID_PHYS_ADDR_RANGE
extern int valid_phys_addr_range(phys_addr_t addr, size_t size);
extern int valid_mmap_phys_addr_range(unsigned long pfn, size_t size);

#include <asm-generic/io.h>
#endif
