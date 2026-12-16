/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_GFLUX_TIME_H
#define _ASM_GFLUX_TIME_H

#include <linux/init.h>
#include <linux/types.h>

/* Register the host timer interrupt and per-CPU clock event device. */
int __init gflux_host_timer_init(void);

#endif /* _ASM_GFLUX_TIME_H */
