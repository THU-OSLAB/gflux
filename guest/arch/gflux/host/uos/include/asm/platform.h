/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_GFLUX_UOS_PLATFORM_H
#define _ASM_GFLUX_UOS_PLATFORM_H
#include <gflux/uos/boot.h>

extern unsigned long gflux_memory_start;
extern unsigned long gflux_memory_size;
extern unsigned long gflux_instance_id;
extern u64 gflux_tsc_hz;
void __noreturn gflux_start_kernel(const struct gflux_boot_info *boot);
void gflux_console_write(const char *text, unsigned int length);
void __noreturn gflux_cpu_stop(unsigned long code);
#endif
