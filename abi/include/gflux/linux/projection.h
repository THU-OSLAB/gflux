/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
#ifndef _GFLUX_LINUX_PROJECTION_H
#define _GFLUX_LINUX_PROJECTION_H

#include <linux/ioctl.h>
#include <linux/types.h>
#include <gflux/linux/mmap.h>

/* Read-only host MM feature query. Successful ioctl returns a bit mask. */
#define GFLUX_DEV_IO_MM_FEATURES _IO(0x1000, 0x1c)


/* Construction-only: the child gflux mmap write lock protects this snapshot. */
#define GFLUX_DEV_IO_PREPARE_FORK_FAULTS _IO(0x1000, 0x1b)
struct gflux_prepare_fork_faults {
	__u32 proc_key;
	__u32 flags;
	__u64 pgd;
	__u64 memory_start;
	__u64 memory_end;
};

/*
 * Version 2: bind an unpublished fork child's software root and a sorted
 * whitelist of readable private-anonymous VMAs. No leaf pages are copied or
 * pinned at registration. Any invalidation retires overlapping ranges before
 * guest pages/tables can be reused; exit unbinds the root before page release.
 */
#define GFLUX_DEV_IO_BIND_FORK_PROJECTION _IO(0x1000, 0x1d)
#define GFLUX_DEV_IO_FLUSH_USER_MM _IO(0x1000, 0x1e)

#define GFLUX_PROJECTION_MAX_RANGES 4096U
struct gflux_projection_range {
	unsigned long long start;
	unsigned long long end;
};

struct gflux_bind_fork_projection {
	unsigned int proc_key;
	unsigned int nr_ranges;
	unsigned long long pgd;
	unsigned long long memory_start;
	unsigned long long memory_end;
	unsigned long long ranges;
};

_Static_assert(sizeof(struct gflux_projection_range) == 16,
	       "gflux_projection_range size");
_Static_assert(sizeof(struct gflux_bind_fork_projection) == 40,
	       "gflux_bind_fork_projection size");

/* Version 1 accepts only the existing four-level, base-page gflux PTE format. */
#define GFLUX_PROJECTION_PT_PRESENT 0x001ULL
#define GFLUX_PROJECTION_PT_HUGE 0x008ULL
#define GFLUX_PROJECTION_PT_NONE 0x010ULL
#define GFLUX_PROJECTION_PT_USER 0x040ULL
#define GFLUX_PROJECTION_PT_EXEC 0x800ULL

#endif
