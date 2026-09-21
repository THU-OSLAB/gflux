/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
#ifndef _UAPI_ASM_GFLUX_BOOT_H
#define _UAPI_ASM_GFLUX_BOOT_H
#define GFLUX_BOOT_MAGIC 0x584c4647U
#define GFLUX_BOOT_VERSION 1U
#define GFLUX_SERVICE_VECTOR 0xfa
#define GFLUX_SERVICE_PRINT 1
#define GFLUX_SERVICE_ABORT 2
#define GFLUX_SERVICE_UNSUPPORTED_HOST 3
#define GFLUX_SERVICE_TIMER 4
#define GFLUX_SERVICE_MAP_KERNEL 5
#define GFLUX_SERVICE_UNMAP_KERNEL 6

#ifndef __ASSEMBLY__
#include <linux/types.h>
struct gflux_boot_info {
	__u32 magic;
	__u16 version;
	__u16 size;
	__u32 cpu_id;
	__u32 cpu_count;
	__u64 memory_start;
	__u64 memory_size;
	__u64 tsc_hz;
};
_Static_assert(sizeof(struct gflux_boot_info) == 40, "gFlux boot ABI size changed");
_Static_assert(__builtin_offsetof(struct gflux_boot_info, memory_start) == 16,
	       "gFlux boot memory offset changed");
_Static_assert(__builtin_offsetof(struct gflux_boot_info, tsc_hz) == 32,
	       "gFlux boot TSC offset changed");
#endif
#endif
