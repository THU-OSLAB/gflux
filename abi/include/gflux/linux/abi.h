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
#include <gflux/linux/elastic.h>
#include <gflux/linux/projection.h>

/* Character devices are allocated dynamically at module init. */

enum {
	GFLUX_DEV = 0,
	GFLUX_MM_DEV,
	GFLUX_LAST_DEV,
	GFLUX_NR_DEVS = GFLUX_LAST_DEV,
};

#define GFLUX_DEV_IO_BASE 0x1000
#define GFLUX_DEV_IO_START_MAP_SHARED _IO(GFLUX_DEV_IO_BASE, 0x2)
#define GFLUX_DEV_IO_END_MAP_SHARED _IO(GFLUX_DEV_IO_BASE, 0x3)
#define GFLUX_DEV_IO_EXECVE _IO(GFLUX_DEV_IO_BASE, 0x4)
#define GFLUX_DEV_IO_DUMP_VMAS _IO(GFLUX_DEV_IO_BASE, 0x5)
#define GFLUX_DEV_IO_COPY_MM _IO(GFLUX_DEV_IO_BASE, 0x6)
#define GFLUX_DEV_IO_RELEASE_MM _IO(GFLUX_DEV_IO_BASE, 0x7)
#define GFLUX_DEV_IO_SWITCH_MM _IO(GFLUX_DEV_IO_BASE, 0x8)
#define GFLUX_DEV_IO_RESERVED_09 _IO(GFLUX_DEV_IO_BASE, 0x9)
#define GFLUX_DEV_IO_GET_BASE_MAPS _IO(GFLUX_DEV_IO_BASE, 0xc)
#define GFLUX_DEV_IO_GET_APP_MAPS _IO(GFLUX_DEV_IO_BASE, 0xd)
#define GFLUX_DEV_IO_GET_APP_SMAPS _IO(GFLUX_DEV_IO_BASE, 0xe)
#define GFLUX_DEV_IO_ALIAS_PAGES _IO(GFLUX_DEV_IO_BASE, 0xf)
#define GFLUX_DEV_IO_UNALIAS_PAGES _IO(GFLUX_DEV_IO_BASE, 0x10)
#define GFLUX_DEV_IO_REPROTECT_ALIASES _IO(GFLUX_DEV_IO_BASE, 0x11)
#define GFLUX_DEV_IO_FORK_ALIAS_BEGIN _IO(GFLUX_DEV_IO_BASE, 0x12)
#define GFLUX_DEV_IO_FORK_ALIAS_END _IO(GFLUX_DEV_IO_BASE, 0x13)
#define GFLUX_DEV_IO_UNALIAS_KERNEL_PAGES _IO(GFLUX_DEV_IO_BASE, 0x15)
#define GFLUX_DEV_IO_RESERVE_ALIAS_RANGE _IO(GFLUX_DEV_IO_BASE, 0x16)
/* COPY_MM creates a fork slot; exec construction has a separate intent. */
#define GFLUX_DEV_IO_COPY_EXEC_MM _IO(GFLUX_DEV_IO_BASE, 0x17)
#define GFLUX_DEV_IO_UNALIAS_USER_MM _IO(GFLUX_DEV_IO_BASE, 0x19)
#define GFLUX_DEV_IO_UPF_SETUP _IO(GFLUX_DEV_IO_BASE, 0x30)
#define GFLUX_DEV_IO_UPF_ROOT _IO(GFLUX_DEV_IO_BASE, 0x31)
#define GFLUX_DEV_IO_UPF_ATTACH _IO(GFLUX_DEV_IO_BASE, 0x32)
#define GFLUX_DEV_IO_UPF_FAULT _IO(GFLUX_DEV_IO_BASE, 0x33)
#define GFLUX_DEV_IO_UPF_SWITCH _IO(GFLUX_DEV_IO_BASE, 0x34)
#define GFLUX_DEV_IO_UPF_TABLE _IO(GFLUX_DEV_IO_BASE, 0x35)

/* Bind the caller as receiver. The returned fd belongs to this thread group.
 * POST takes a vector number. A signal marks the empty-to-pending transition.
 * The receiver drains CLAIM until zero, including on interrupt re-enable.
 * Positive claims return vector + 1, highest pending vector first.
 */
#define GFLUX_DEV_IO_BIND_THREAD_IRQ _IO(GFLUX_DEV_IO_BASE, 0x40)
#define GFLUX_THREAD_IRQ_POST        _IO(GFLUX_DEV_IO_BASE, 0x41)
#define GFLUX_THREAD_IRQ_CLAIM       _IO(GFLUX_DEV_IO_BASE, 0x42)
/* Allocate an empty application page table alongside the trusted execution
 * view. These constructors publish both lifetimes under the same process key.
 */
#define GFLUX_DEV_IO_COPY_PAIRED_MM       _IO(GFLUX_DEV_IO_BASE, 0x44)
#define GFLUX_DEV_IO_COPY_PAIRED_EXEC_MM  _IO(GFLUX_DEV_IO_BASE, 0x45)
#define GFLUX_DEV_IO_POSSIBLE_CPUS   _IO(GFLUX_DEV_IO_BASE, 0x43)

#define GFLUX_DEV_NAME "gflux"
#define GFLUX_MM_DEV_NAME GFLUX_DEV_NAME "_mm"
#define GFLUX_DEV_PATH "/dev/" GFLUX_DEV_NAME
#define GFLUX_MM_DEV_PATH "/dev/" GFLUX_MM_DEV_NAME

struct gflux_shm {
	int nr_cpus;
	int used_cpus;
};
struct gflux_execve_args {
	char *filename;
	char **argv;
	char **envp;
};


#endif /* _GFLUX_HOST_ABI_H */
