/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_GFLUX_GUEST_H
#define _ASM_GFLUX_GUEST_H
#include <uapi/asm/gflux_boot.h>
extern unsigned long gflux_guest_memory_start;
extern u64 gflux_guest_tsc_hz;
void gflux_guest_rebind_notify(void);
void __noreturn gflux_guest_stop(unsigned long code);
int gflux_guest_install_stdio(void);
long gflux_guest_map_pages(unsigned long address, unsigned long physical,
			  unsigned long pages, unsigned long protection);
long gflux_guest_unmap_pages(unsigned long address, unsigned long pages);
#endif
