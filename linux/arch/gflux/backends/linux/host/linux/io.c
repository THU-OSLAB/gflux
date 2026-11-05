// SPDX-License-Identifier: GPL-2.0-only
#include <linux/errno.h>
#include <linux/stddef.h>
#include <asm/host_io.h>

/* Linux-hosted devices use explicit file/DMA mappings, not physical MMIO. */
void *flux_host_ioremap(long addr, int size)
{
	return NULL;
}

int flux_host_iomem_access(const volatile void *addr, void *value, int size,
			  int write)
{
	return -EOPNOTSUPP;
}
