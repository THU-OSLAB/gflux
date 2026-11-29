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
#define GFLUX_DEV_IO_RELEASE_MM _IO(GFLUX_DEV_IO_BASE, 0x7)
#define GFLUX_DEV_IO_SWITCH_MM _IO(GFLUX_DEV_IO_BASE, 0x8)
#define GFLUX_DEV_IO_ALIAS_PAGES _IO(GFLUX_DEV_IO_BASE, 0xf)
#define GFLUX_DEV_IO_UNALIAS_PAGES _IO(GFLUX_DEV_IO_BASE, 0x10)
#define GFLUX_DEV_IO_FORK_ALIAS_BEGIN _IO(GFLUX_DEV_IO_BASE, 0x12)
#define GFLUX_DEV_IO_FORK_ALIAS_END _IO(GFLUX_DEV_IO_BASE, 0x13)
#define GFLUX_DEV_IO_UNALIAS_KERNEL_PAGES _IO(GFLUX_DEV_IO_BASE, 0x15)
#define GFLUX_DEV_IO_RESERVE_ALIAS_RANGE _IO(GFLUX_DEV_IO_BASE, 0x16)
#define GFLUX_DEV_IO_UNALIAS_USER_MM _IO(GFLUX_DEV_IO_BASE, 0x19)
/* Successful MM_FEATURES returns a bit mask. */
#define GFLUX_DEV_IO_MM_FEATURES _IO(GFLUX_DEV_IO_BASE, 0x1c)
#define GFLUX_DEV_IO_POSSIBLE_CPUS _IO(GFLUX_DEV_IO_BASE, 0x43)

/* Allocate an empty application page table alongside the trusted execution
 * view. These constructors publish both lifetimes under the same process key.
 */
#define GFLUX_DEV_IO_COPY_MM _IO(GFLUX_DEV_IO_BASE, 0x44)
#define GFLUX_DEV_IO_COPY_EXEC_MM _IO(GFLUX_DEV_IO_BASE, 0x45)
/* REGISTER_RAM takes a byte size starting at GFLUX_PHYS_BASE. */
#define GFLUX_DEV_IO_REGISTER_RAM _IO(GFLUX_DEV_IO_BASE, 0x46)
#define GFLUX_DEV_IO_PTE_PUBLISH _IO(GFLUX_DEV_IO_BASE, 0x47)
#define GFLUX_DEV_IO_PTE_REVOKE _IO(GFLUX_DEV_IO_BASE, 0x48)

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
