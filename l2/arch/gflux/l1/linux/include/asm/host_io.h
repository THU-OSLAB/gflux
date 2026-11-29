/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _ASM_FLUX_HOST_IO_H
#define _ASM_FLUX_HOST_IO_H
void *flux_host_ioremap(long addr, int size);
int flux_host_iomem_access(const volatile void *addr, void *value, int size,
			  int write);
#endif
