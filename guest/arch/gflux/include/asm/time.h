/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_GFLUX_TIME_H
#define _ASM_GFLUX_TIME_H

#include <linux/init.h>
#include <linux/types.h>

struct timespec64;

/*
 * Host-provided wall clock. Fills @ts with the persistent (CLOCK_REALTIME)
 * time, or the epoch when the host has no clock sample.
 */
void gflux_host_wall_clock_read(struct timespec64 *ts);

/*
 * Host-provided TSC frequency in kHz, or 0 when the host has none. *override
 * is true when the value replaces the CPUID ratio (the Linux command-line
 * frequency); it is false when the value only fills a gap left by CPUID (the
 * uos boot header).
 */
u32 __init gflux_host_tsc_khz(bool *override);

/* Register the host timer interrupt and per-CPU clock event device. */
int __init gflux_host_timer_init(void);

#endif /* _ASM_GFLUX_TIME_H */
