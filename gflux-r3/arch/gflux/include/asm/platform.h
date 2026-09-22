/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_GFLUX_PLATFORM_H
#define _ASM_GFLUX_PLATFORM_H
#include <uapi/asm/gflux_boot.h>
extern unsigned long gflux_memory_start;
extern u64 gflux_tsc_hz;
void gflux_rebind_notify(void);
void __noreturn gflux_stop(unsigned long code);
int gflux_install_stdio(void);
long gflux_r0_map_kernel_pages(unsigned long address, unsigned long physical,
			  unsigned long pages, unsigned long protection);
long gflux_r0_unmap_kernel_pages(unsigned long address, unsigned long pages);
#endif
