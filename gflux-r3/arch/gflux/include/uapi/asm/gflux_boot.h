/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
#ifndef _UAPI_ASM_GFLUX_BOOT_H
#define _UAPI_ASM_GFLUX_BOOT_H
#define GFLUX_BOOT_MAGIC 0x584c4647U
#define GFLUX_BOOT_VERSION 2U
#define GFLUX_BOOT_RESERVED_MAX 4
#define GFLUX_SERVICE_VECTOR 0xfa
#define GFLUX_SERVICE_PRINT 1
#define GFLUX_SERVICE_ABORT 2
#define GFLUX_SERVICE_UNSUPPORTED_HOST 3
#define GFLUX_SERVICE_TIMER 4
#define GFLUX_SERVICE_MAP_KERNEL 5
#define GFLUX_SERVICE_UNMAP_KERNEL 6
#define GFLUX_SERVICE_MM_CREATE 7
#define GFLUX_SERVICE_MM_DESTROY 8
#define GFLUX_SERVICE_MM_SWITCH 9
#define GFLUX_SERVICE_MM_SYNC 10
#define GFLUX_SERVICE_MM_INVALIDATE 11
#define GFLUX_SERVICE_MM_RESERVE 12
#define GFLUX_SERVICE_EXCEPTION_REGISTER 13
#define GFLUX_SERVICE_CONTEXT_RESUME 14
#define GFLUX_SERVICE_SET_GSBASE 15
#define GFLUX_SERVICE_MM_REWRITE_BEGIN 16
#define GFLUX_SERVICE_MM_REWRITE_END 17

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
};
_Static_assert(sizeof(struct gflux_boot_info) == 112, "gFlux boot ABI size changed");
_Static_assert(__builtin_offsetof(struct gflux_boot_info, reserved) == 48,
	       "gFlux boot reserved-range offset changed");
_Static_assert(__builtin_offsetof(struct gflux_boot_info, memory_start) == 16,
	       "gFlux boot memory offset changed");
_Static_assert(__builtin_offsetof(struct gflux_boot_info, tsc_hz) == 32,
	       "gFlux boot TSC offset changed");
#endif
#endif
