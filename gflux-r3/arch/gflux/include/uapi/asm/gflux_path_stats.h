/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
#ifndef _UAPI_GFLUX_PATH_STATS_H
#define _UAPI_GFLUX_PATH_STATS_H
#include <linux/ioctl.h>
#include "gflux_boot.h"

#define GFLUX_PATH_STATS_VERSION 2
/* v1 remains a supported prefix, with its original ioctl size and version. */
struct gflux_path_snapshot_v1 {
	__u32 version;
	__u32 cpu;
	__u64 tsc_hz;
	__u64 counters[GFLUX_PATH_COUNTER_COUNT_V1];
};
struct gflux_path_snapshot {
	__u32 version;
	__u32 cpu;
	__u64 tsc_hz;
	__u64 counters[GFLUX_PATH_COUNTER_COUNT];
};
#define GFLUX_PATH_STATS_SNAPSHOT _IOR('G', 0x50, struct gflux_path_snapshot)
#define GFLUX_PATH_STATS_SNAPSHOT_V1 _IOR('G', 0x50, struct gflux_path_snapshot_v1)
_Static_assert(sizeof(struct gflux_path_snapshot_v1) == 128, "v1 path snapshot ABI size");
_Static_assert(sizeof(struct gflux_path_snapshot) == 144, "path snapshot ABI size");
#endif
