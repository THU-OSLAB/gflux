/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
#ifndef _UAPI_ASM_GFLUX_BOOT_H
#define _UAPI_ASM_GFLUX_BOOT_H
#include "syscall.h"
#define GFLUX_BOOT_MAGIC 0x584c4647U
#define GFLUX_BOOT_VERSION 9U
#define GFLUX_BOOT_RESERVED_MAX 2

#ifndef __ASSEMBLY__
#include <linux/types.h>
struct gflux_reserved_range {
	__u64 start;
	__u64 end;
};
/* Page-aligned shared ranges: immutable image pages and the Seed control
 * page. offset is relative to the guest direct-map base; physical is a VM-owned
 * Seed GPA. Permissions remain in the hardware PTEs.
 */
struct gflux_shared_segment {
	__u64 offset;
	__u64 bytes;
	__u64 physical;
};
struct gflux_boot_info {
	__u32 magic;
	__u16 version;
	__u16 size;
	__u32 cpu_id;
	__u32 cpu_count;
	__u64 memory_start;
	__u64 memory_size;
	__u64 tsc_hz;
	__u64 reserved_count;
	struct gflux_reserved_range reserved[GFLUX_BOOT_RESERVED_MAX];
	__u64 pt_start;
	__u64 pt_size;
	__u64 pt_bootstrap_pages;
	/* UTC seconds at rtc_tsc; ~0ULL means the guest RTC was unavailable. */
	__u64 rtc_seconds;
	__u64 rtc_tsc;
	__u64 physical_bias;
	__u64 instance_id;
	/* Shared segment table VA; zero count retains affine image backing. */
	__u64 shared_segments;
	__u64 shared_count;
	/* Kernel-key calibration state VA, or zero for an uncached image. */
	__u64 seed_state;
};
_Static_assert(sizeof(struct gflux_shared_segment) == 24, "gflux shared segment ABI size");
_Static_assert(sizeof(struct gflux_boot_info) == 160, "gflux boot ABI size changed");
_Static_assert(__builtin_offsetof(struct gflux_boot_info, rtc_seconds) == 104,
	       "gflux boot RTC offset changed");
_Static_assert(__builtin_offsetof(struct gflux_boot_info, reserved) == 48,
	       "gflux boot reserved-range offset changed");
_Static_assert(__builtin_offsetof(struct gflux_boot_info, memory_start) == 16,
	       "gflux boot memory offset changed");
_Static_assert(__builtin_offsetof(struct gflux_boot_info, tsc_hz) == 32,
	       "gflux boot TSC offset changed");
#endif
#endif
