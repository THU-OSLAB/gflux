/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_GFLUX_HOST_SMP_H
#define _ASM_GFLUX_HOST_SMP_H

#include <gflux/linux/host_ops.h>

#include <asm/processor.h>

extern char **early_debug_buf;

static inline char *gflux_debug_buf(void)
{
	return early_debug_buf[get_host_cpu_id()];
}

/* Variadic printf-style formatting cannot be a static inline function. */
#define gflux_debug(fmt, ...)                                          \
	do {                                                         \
		char *buf = gflux_debug_buf();                      \
		sprintf(buf, "[%2d] <gflux kernel>: " fmt,           \
			get_host_cpu_id(), ##__VA_ARGS__);           \
		gflux_ops_print(buf, strlen(buf));                   \
	} while (0)

extern int gflux_timer_irq_init(void);

#endif /* _ASM_GFLUX_HOST_SMP_H */
