/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
#ifndef _UAPI_GFLUX_CORE_H
#define _UAPI_GFLUX_CORE_H
#include <linux/types.h>

/* Diagnostic snapshot from the calling home CPU; no remote control API.
 * Counters are cumulative per home CPU and shared by its resident instances.
 */
struct gflux_core_state {
	__u64 cpu;
	__u64 instance;
	__u64 handoffs;
	__u64 preemptions;
	__u64 halts;
};
_Static_assert(sizeof(struct gflux_core_state) == 40, "gFlux core state ABI");
#endif
