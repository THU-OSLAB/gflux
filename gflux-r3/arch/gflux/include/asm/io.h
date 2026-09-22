/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_GFLUX_IO_H
#define _ASM_GFLUX_IO_H

#include <linux/types.h>

/* R0 grants only page-isolated virtio regions. MSI-X stays inaccessible. */
#define ioremap ioremap
void __iomem *ioremap(phys_addr_t offset, size_t size);
#define iounmap iounmap
void iounmap(volatile void __iomem *addr);
bool gflux_mmio_pfn_allowed(phys_addr_t physical);

#define ARCH_HAS_VALID_PHYS_ADDR_RANGE
extern int valid_phys_addr_range(phys_addr_t addr, size_t size);
extern int valid_mmap_phys_addr_range(unsigned long pfn, size_t size);

#include <asm-generic/io.h>
#endif
