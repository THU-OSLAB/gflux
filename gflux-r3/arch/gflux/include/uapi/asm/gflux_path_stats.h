/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
#ifndef _UAPI_GFLUX_PATH_STATS_H
#define _UAPI_GFLUX_PATH_STATS_H
#include <linux/ioctl.h>
#include "gflux_boot.h"

/* All R0 syscalls, including notification sends, share the syscall counter. */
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
