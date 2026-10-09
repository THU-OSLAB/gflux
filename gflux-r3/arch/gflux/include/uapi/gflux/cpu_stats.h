/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
#ifndef _UAPI_GFLUX_CPU_STATS_H
#define _UAPI_GFLUX_CPU_STATS_H
#include <linux/types.h>

/* Diagnostic snapshot from the calling R0 CPU; no remote control API.
 * Counters are cumulative per R0 CPU and shared by its resident instances.
 */
struct gflux_cpu_stats {
	__u64 r0cpu;
	__u64 instance_id;
	__u64 handoffs;
	__u64 preemptions;
	__u64 halts;
};
_Static_assert(sizeof(struct gflux_cpu_stats) == 40, "gFlux CPU stats ABI");
#endif
