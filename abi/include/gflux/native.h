/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
#ifndef _GFLUX_NATIVE_H
#define _GFLUX_NATIVE_H

#include <linux/types.h>

#define GFLUX_NATIVE_MAGIC 0x47464e31U
#define GFLUX_NATIVE_VERSION 1
#define GFLUX_NATIVE_SIGNAL_VERSION 2
#define GFLUX_NATIVE_X86 1
#define GFLUX_NATIVE_UINTR 1U
#define GFLUX_NATIVE_MPK 2U
#define GFLUX_NATIVE_SMP 8U
#define GFLUX_NATIVE_FNET 16U
#define GFLUX_NATIVE_SPDK 32U
#define GFLUX_NATIVE_DIRECT_LIBC 64U
#define GFLUX_NATIVE_EXEC_CONTROL 128U
/* host.uipi points to one worker endpoint fd per logical CPU. */
#define GFLUX_NATIVE_SIGNAL_IPI 512U
#define GFLUX_NATIVE_POSIX_USER_RETURN 1024U
#define GFLUX_NATIVE_TIMER_FRAME 256U
/* Signal zero denotes a validated worker timer event at the native entry. */
#define GFLUX_NATIVE_EVENT_TIMER 0
#define GFLUX_NATIVE_EVENT_WORKER_IRQ (-1)

struct gflux_native_description {
	__u32 magic;
	__u16 version;
	__u16 arch;
	__u32 bytes;
	__u32 features;
	__u32 max_cpus;
	__u32 host_bytes;
	__u32 ops_bytes;
	__u32 uipi_bytes;
	__u64 physical_base;
	__u64 rodata_address;
	__u64 return_address;
	__u64 return_bytes;
	__u32 application_rights;
	__u32 kernel_key;
	__u32 application_key;
	__u32 shared_key;
	__u32 signal_slots;
	__u32 reserved;
};

/* Fixed layout; optional features use NULL instead of removing members. */
struct gflux_native_host {
	const char *interpreter;
	unsigned long hwcap;
	unsigned long hwcap2;
	const void *operations;
	void *spdk;
	void *uipi;
	void (*main)(void *);
	unsigned long *fsbases;
	int possible_cpus;
	int cpus;
	int *wait_status;
	unsigned long counter_hz;
};

const struct gflux_native_description *gflux_native_describe(void);
int gflux_native_start(const struct gflux_native_host *host, const char *command_line);

#endif
