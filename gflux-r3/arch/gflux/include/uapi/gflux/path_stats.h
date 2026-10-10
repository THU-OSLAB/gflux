/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
#ifndef _UAPI_GFLUX_PATH_STATS_H
#define _UAPI_GFLUX_PATH_STATS_H
#include <linux/ioctl.h>
#include <linux/types.h>

/* Wire indices: keep existing values stable when extending the snapshot ABI.
 * R0 generates its typed PathCounter directly from this enum.
 */
enum gflux_path_counter {
	GFLUX_PATH_SYSCALLS = 0,
	GFLUX_PATH_CONTEXT_RESUME = 1,
	GFLUX_PATH_EXCEPTIONS = 2,
	GFLUX_PATH_NOTIFICATIONS = 3,
	GFLUX_PATH_MM_FENCES = 4,
	GFLUX_PATH_MM_SWITCHES = 5,
	GFLUX_PATH_TLB_IPIS = 6,
	GFLUX_PATH_NOTIFY_IPIS = 7,
	GFLUX_PATH_NOTIFY_POLLS = 8,
	GFLUX_PATH_PAGE_FAULTS = 9,
	GFLUX_PATH_TIMER_SYSCALLS = 10,
	GFLUX_PATH_PCID_HITS = 11,
	GFLUX_PATH_CR3_FLUSHES = 12,
	GFLUX_PATH_TLB_ALL_FLUSHES = 13,
	GFLUX_PATH_NOTIFY_SENDS = 14,
	GFLUX_PATH_NOTIFY_RETURNS = 15,
	GFLUX_PATH_COUNTER_COUNT,
};

/* All R0 syscalls, including notification sends, share the syscall counter.
 * PCID/CR3 counters cover R3 MM operations. R0 resident dispatch is counted
 * in CPU stats; TLB requests/namespace fences are charged to their owner.
 */
#define GFLUX_PATH_STATS_VERSION 3
struct gflux_path_snapshot {
	__u32 version;
	__u32 cpu;
	__u64 tsc_hz;
	__u64 counters[GFLUX_PATH_COUNTER_COUNT];
};
#define GFLUX_PATH_STATS_SNAPSHOT _IOR('G', 0x50, struct gflux_path_snapshot)
_Static_assert(sizeof(struct gflux_path_snapshot) == 144, "path snapshot ABI size");
#endif
