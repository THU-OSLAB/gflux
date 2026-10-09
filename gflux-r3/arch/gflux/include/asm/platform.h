/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_GFLUX_PLATFORM_H
#define _ASM_GFLUX_PLATFORM_H
#include <uapi/gflux/boot.h>

extern unsigned long gflux_memory_start;
extern unsigned long gflux_memory_size;
extern unsigned long gflux_instance_id;
extern u64 gflux_tsc_hz;
void __noreturn gflux_start_kernel(const struct gflux_boot_info *boot);
void gflux_console_write(const char *text, unsigned int length);
u64 gflux_clock_read(void);
struct timespec64;
void gflux_wall_clock_read(struct timespec64 *ts);
int gflux_timer_init(void);
void gflux_rebind_notify(void);
void __noreturn gflux_cpu_stop(unsigned long code);
extern int gflux_console_irq;
#endif
