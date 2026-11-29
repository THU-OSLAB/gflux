/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_GFLUX_HOST_SMP_H
#define _ASM_GFLUX_HOST_SMP_H

#include <gflux/linux/host_ops.h>

extern char **early_debug_buf;
#define gflux_debug_buf early_debug_buf[get_host_cpu_id()]
#define gflux_debug(fmt, ...)                                          \
	do {                                                         \
		sprintf(gflux_debug_buf, "[%2d] <gflux kernel>: " fmt,   \
			get_host_cpu_id(), ##__VA_ARGS__);           \
		gflux_ops_print(gflux_debug_buf, strlen(gflux_debug_buf)); \
	} while (0)

extern int gflux_timer_irq_init(void);

#ifdef CONFIG_SMP
extern int gflux_ipi_init(void);

#include <asm/clock.h>
#endif

#endif /* _ASM_GFLUX_HOST_SMP_H */
