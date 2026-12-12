/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
#ifndef _GFLUX_HOST_ABI_H
#define _GFLUX_HOST_ABI_H

/*
 * Shared device contract for the host module, gflux runtime, and gflux kernel.
 * Keep ioctl numbers and wire layouts here; callers own their local wrappers.
 * Architecture-specific register and address layouts live in their own headers.
  */
#include <linux/ioctl.h>
#include <linux/types.h>
#include <gflux/linux/signal.h>
#include <gflux/linux/mmap.h>

/* Character devices are allocated dynamically at module init. */

enum {
	GFLUX_DEV = 0,
	GFLUX_MM_DEV,
	GFLUX_LAST_DEV,
	GFLUX_NR_DEVS = GFLUX_LAST_DEV,
};

#define GFLUX_DEV_IO_BASE 0x1000
/* Successful MM_FEATURES returns a bit mask. */
#define GFLUX_DEV_IO_MM_FEATURES _IO(GFLUX_DEV_IO_BASE, 0x1c)
#define GFLUX_DEV_IO_POSSIBLE_CPUS _IO(GFLUX_DEV_IO_BASE, 0x43)

#define GFLUX_DEV_IO_ASPACE_CREATE _IO(GFLUX_DEV_IO_BASE, 0x49)
#define GFLUX_DEV_IO_ASPACE_DESTROY _IO(GFLUX_DEV_IO_BASE, 0x4a)
#define GFLUX_DEV_IO_ASPACE_BIND _IO(GFLUX_DEV_IO_BASE, 0x4b)
#define GFLUX_DEV_IO_MAP_VMALLOC _IO(GFLUX_DEV_IO_BASE, 0x4c)

/*
 * Ring2 host calls enter the host SYSCALL path through a CPL3 trampoline page
 * and stack the host process maps.
 */
struct gflux_ring2_trampoline {
	__u64 code;
	__u64 stack;
};
#define GFLUX_DEV_IO_RING2_TRAMPOLINE _IOW(GFLUX_DEV_IO_BASE, 0x55, struct gflux_ring2_trampoline)
/* REGISTER_RAM takes a byte size starting at GFLUX_PHYS_BASE. */
#define GFLUX_DEV_IO_REGISTER_RAM _IO(GFLUX_DEV_IO_BASE, 0x46)
/* Mixed modify/revoke PTE operation batch. */
#define GFLUX_DEV_IO_PTE_BATCH _IO(GFLUX_DEV_IO_BASE, 0x47)

/*
 * A host descriptor's readiness wakes a guest CPU event vector: the module
 * polls @fd in the host process and sets bit @vector of CPU @cpu's pending
 * word when @events occur. The guest owns vector allocation and unbinds
 * before closing the descriptor.
 */
struct gflux_host_event {
	__u32 fd;
	__u32 events;
	__u32 cpu;
	__u32 vector;
};
#define GFLUX_DEV_IO_EVENT_BIND _IOW(GFLUX_DEV_IO_BASE, 0x4d, struct gflux_host_event)
#define GFLUX_DEV_IO_EVENT_UNBIND _IOW(GFLUX_DEV_IO_BASE, 0x4e, struct gflux_host_event)

/* Queued bindings share a vector. Each fd occupies at most one entry in
 * the context's ready list. TAKE returns the number of records copied.
 * A delivered direction stays disarmed until the guest reaches EAGAIN.
 * ARM returns any intervening wake bits; it never asks the file to poll.
 */
#define GFLUX_HOST_EVENT_QUEUED (1U << 31)
struct gflux_ready_event {
	__u32 fd;
	__u32 events;
};
struct gflux_ready_batch {
	struct gflux_ready_event records[16];
};
#define GFLUX_DEV_IO_EVENT_TAKE _IOR(GFLUX_DEV_IO_BASE, 0x4f, struct gflux_ready_batch)

#define GFLUX_DEV_IO_EVENT_ARM _IOW(GFLUX_DEV_IO_BASE, 0x51, struct gflux_ready_event)

#define GFLUX_DEV_NAME "gflux"
#define GFLUX_MM_DEV_NAME GFLUX_DEV_NAME "_mm"
#define GFLUX_DEV_PATH "/dev/" GFLUX_DEV_NAME
#define GFLUX_MM_DEV_PATH "/dev/" GFLUX_MM_DEV_NAME

struct gflux_shm {
	int nr_cpus;
	int used_cpus;
};

#endif /* _GFLUX_HOST_ABI_H */
