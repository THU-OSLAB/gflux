/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
#ifndef _FLUX_HOST_ABI_H
#define _FLUX_HOST_ABI_H

/*
 * Shared device contract for the host module, Flux runtime, and Flux kernel.
 * Keep ioctl numbers and wire layouts here; callers own their local wrappers.
 * Architecture-specific register and address layouts live in their own headers.
  */
#include <linux/ioctl.h>
#include <linux/types.h>
#include <gflux/linux/signal.h>
#include <gflux/linux/mmap.h>
#include <gflux/linux/elastic.h>
#include <gflux/linux/projection.h>

/* Character devices are allocated dynamically at module init. */

enum {
	FLUX_DEV = 0,
	FLUX_MM_DEV,
	FLUX_LAST_DEV,
	FLUX_NR_DEVS = FLUX_LAST_DEV,
};

#define FLUX_DEV_IO_BASE 0x1000
#define FLUX_DEV_IO_START_MAP_SHARED _IO(FLUX_DEV_IO_BASE, 0x2)
#define FLUX_DEV_IO_END_MAP_SHARED _IO(FLUX_DEV_IO_BASE, 0x3)
#define FLUX_DEV_IO_EXECVE _IO(FLUX_DEV_IO_BASE, 0x4)
#define FLUX_DEV_IO_DUMP_VMAS _IO(FLUX_DEV_IO_BASE, 0x5)
#define FLUX_DEV_IO_COPY_MM _IO(FLUX_DEV_IO_BASE, 0x6)
#define FLUX_DEV_IO_RELEASE_MM _IO(FLUX_DEV_IO_BASE, 0x7)
#define FLUX_DEV_IO_SWITCH_MM _IO(FLUX_DEV_IO_BASE, 0x8)
#define FLUX_DEV_IO_RESERVED_09 _IO(FLUX_DEV_IO_BASE, 0x9)
#define FLUX_DEV_IO_GET_BASE_MAPS _IO(FLUX_DEV_IO_BASE, 0xc)
#define FLUX_DEV_IO_GET_APP_MAPS _IO(FLUX_DEV_IO_BASE, 0xd)
#define FLUX_DEV_IO_GET_APP_SMAPS _IO(FLUX_DEV_IO_BASE, 0xe)
#define FLUX_DEV_IO_ALIAS_PAGES _IO(FLUX_DEV_IO_BASE, 0xf)
#define FLUX_DEV_IO_UNALIAS_PAGES _IO(FLUX_DEV_IO_BASE, 0x10)
#define FLUX_DEV_IO_REPROTECT_ALIASES _IO(FLUX_DEV_IO_BASE, 0x11)
#define FLUX_DEV_IO_FORK_ALIAS_BEGIN _IO(FLUX_DEV_IO_BASE, 0x12)
#define FLUX_DEV_IO_FORK_ALIAS_END _IO(FLUX_DEV_IO_BASE, 0x13)
#define FLUX_DEV_IO_UNALIAS_KERNEL_PAGES _IO(FLUX_DEV_IO_BASE, 0x15)
#define FLUX_DEV_IO_RESERVE_ALIAS_RANGE _IO(FLUX_DEV_IO_BASE, 0x16)
/* COPY_MM creates a fork slot; exec construction has a separate intent. */
#define FLUX_DEV_IO_COPY_EXEC_MM _IO(FLUX_DEV_IO_BASE, 0x17)
#define FLUX_DEV_IO_UNALIAS_USER_MM _IO(FLUX_DEV_IO_BASE, 0x19)
#define FLUX_DEV_IO_UPF_SETUP _IO(FLUX_DEV_IO_BASE, 0x30)
#define FLUX_DEV_IO_UPF_ROOT _IO(FLUX_DEV_IO_BASE, 0x31)
#define FLUX_DEV_IO_UPF_ATTACH _IO(FLUX_DEV_IO_BASE, 0x32)
#define FLUX_DEV_IO_UPF_FAULT _IO(FLUX_DEV_IO_BASE, 0x33)
#define FLUX_DEV_IO_UPF_SWITCH _IO(FLUX_DEV_IO_BASE, 0x34)
#define FLUX_DEV_IO_UPF_TABLE _IO(FLUX_DEV_IO_BASE, 0x35)

/* Bind the caller as receiver. The returned fd belongs to this thread group.
 * POST takes a vector number. A signal marks the empty-to-pending transition.
 * The receiver drains CLAIM until zero, including on interrupt re-enable.
 * Positive claims return vector + 1, highest pending vector first.
 */
#define FLUX_DEV_IO_BIND_WORKER_IRQ _IO(FLUX_DEV_IO_BASE, 0x40)
#define FLUX_WORKER_IRQ_POST        _IO(FLUX_DEV_IO_BASE, 0x41)
#define FLUX_WORKER_IRQ_CLAIM       _IO(FLUX_DEV_IO_BASE, 0x42)
/* Allocate an empty application page table alongside the trusted execution
 * view. These constructors publish both lifetimes under the same process key.
 */
#define FLUX_DEV_IO_COPY_PAIRED_MM       _IO(FLUX_DEV_IO_BASE, 0x44)
#define FLUX_DEV_IO_COPY_PAIRED_EXEC_MM  _IO(FLUX_DEV_IO_BASE, 0x45)
#define FLUX_DEV_IO_POSSIBLE_CPUS   _IO(FLUX_DEV_IO_BASE, 0x43)

#define FLUX_DEV_NAME "flux"
#define FLUX_MM_DEV_NAME FLUX_DEV_NAME "_mm"
#define FLUX_DEV_PATH "/dev/" FLUX_DEV_NAME
#define FLUX_MM_DEV_PATH "/dev/" FLUX_MM_DEV_NAME

struct flux_shm {
	int nr_cpus;
	int used_cpus;
};
struct flux_execve_args {
	char *filename;
	char **argv;
	char **envp;
};


#endif /* _FLUX_HOST_ABI_H */
