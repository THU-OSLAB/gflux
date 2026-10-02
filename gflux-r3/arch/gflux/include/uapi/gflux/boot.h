/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
#ifndef _UAPI_ASM_GFLUX_BOOT_H
#define _UAPI_ASM_GFLUX_BOOT_H
#include "syscall.h"
#define GFLUX_BOOT_MAGIC 0x584c4647U
#define GFLUX_BOOT_VERSION 5U
#define GFLUX_BOOT_RESERVED_MAX 2
#define GFLUX_DEVICE_SOFT_VECTOR 8
#define GFLUX_DEVICE_IRQ_COUNT 32
#define GFLUX_CONSOLE_SOFT_VECTOR 7

#ifndef __ASSEMBLY__
#include <linux/types.h>
struct gflux_reserved_range {
	__u64 start;
	__u64 end;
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
};
_Static_assert(sizeof(struct gflux_boot_info) == 120, "gFlux boot ABI size changed");
_Static_assert(__builtin_offsetof(struct gflux_boot_info, rtc_seconds) == 104,
	       "gFlux boot RTC offset changed");
_Static_assert(__builtin_offsetof(struct gflux_boot_info, reserved) == 48,
	       "gFlux boot reserved-range offset changed");
_Static_assert(__builtin_offsetof(struct gflux_boot_info, memory_start) == 16,
	       "gFlux boot memory offset changed");
_Static_assert(__builtin_offsetof(struct gflux_boot_info, tsc_hz) == 32,
	       "gFlux boot TSC offset changed");
#endif
#endif
