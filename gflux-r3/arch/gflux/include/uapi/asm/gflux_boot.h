/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
#ifndef _UAPI_ASM_GFLUX_BOOT_H
#define _UAPI_ASM_GFLUX_BOOT_H
#define GFLUX_BOOT_MAGIC 0x584c4647U
#define GFLUX_BOOT_VERSION 4U
#define GFLUX_BOOT_RESERVED_MAX 2
#define GFLUX_SERVICE_VECTOR 0xfa
#define GFLUX_SERVICE_PRINT 1
#define GFLUX_SERVICE_ABORT 2
#define GFLUX_SERVICE_UNSUPPORTED_HOST 3
#define GFLUX_SERVICE_TIMER 4
#define GFLUX_SERVICE_MM_CREATE 7
#define GFLUX_SERVICE_MM_DESTROY 8
#define GFLUX_SERVICE_MM_SWITCH 9
#define GFLUX_SERVICE_MM_INVALIDATE 11
#define GFLUX_SERVICE_EXCEPTION_REGISTER 13
#define GFLUX_SERVICE_CONTEXT_RESUME 14
#define GFLUX_SERVICE_SET_GSBASE 15
#define GFLUX_SERVICE_MM_ROOT 18
#define GFLUX_SERVICE_PATH_COUNTERS 19
#define GFLUX_SERVICE_CONSOLE_READ 20
#define GFLUX_SERVICE_CONSOLE_WRITE 21
#define GFLUX_SERVICE_CONSOLE_NOTIFY 22
#define GFLUX_SERVICE_PCI_READ 23
#define GFLUX_SERVICE_PCI_WRITE 24
#define GFLUX_SERVICE_MMIO_CHECK 25
#define GFLUX_SERVICE_MSIX_CHECK 26
#define GFLUX_SERVICE_MSIX_READ 27
#define GFLUX_SERVICE_MSIX_WRITE 28
#define GFLUX_SERVICE_IRQ_BIND 29
#define GFLUX_SERVICE_IRQ_UNBIND 30
#define GFLUX_SERVICE_IRQ_MESSAGE 31
#define GFLUX_DEVICE_SOFT_VECTOR 8
#define GFLUX_DEVICE_IRQ_COUNT 32
#define GFLUX_CONSOLE_SOFT_VECTOR 7
#define GFLUX_PATH_SERVICES 0
#define GFLUX_PATH_CONTEXT_RESUME 1
#define GFLUX_PATH_EXCEPTIONS 2
#define GFLUX_PATH_NOTIFICATIONS 3
#define GFLUX_PATH_MM_FENCES 4
#define GFLUX_PATH_MM_SWITCHES 5
#define GFLUX_PATH_TLB_IPIS 6
#define GFLUX_PATH_NOTIFY_IPIS 7
#define GFLUX_PATH_NOTIFY_POLLS 8
#define GFLUX_PATH_PAGE_FAULTS 9
#define GFLUX_PATH_TIMER_SERVICES 10
#define GFLUX_PATH_PCID_HITS 11
#define GFLUX_PATH_CR3_FLUSHES 12
#define GFLUX_PATH_TLB_ALL_FLUSHES 13
#define GFLUX_PATH_NOTIFY_SENDS 14
#define GFLUX_PATH_NOTIFY_RETURNS 15
#define GFLUX_PATH_COUNTER_COUNT_V1 14
#define GFLUX_PATH_COUNTER_COUNT 16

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
};
_Static_assert(sizeof(struct gflux_boot_info) == 104, "gFlux boot ABI size changed");
_Static_assert(__builtin_offsetof(struct gflux_boot_info, reserved) == 48,
	       "gFlux boot reserved-range offset changed");
_Static_assert(__builtin_offsetof(struct gflux_boot_info, memory_start) == 16,
	       "gFlux boot memory offset changed");
_Static_assert(__builtin_offsetof(struct gflux_boot_info, tsc_hz) == 32,
	       "gFlux boot TSC offset changed");
#endif
#endif
