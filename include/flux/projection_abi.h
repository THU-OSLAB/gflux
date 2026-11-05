/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
#ifndef _FLUX_PROJECTION_ABI_H
#define _FLUX_PROJECTION_ABI_H

#include <linux/ioctl.h>
#include <linux/types.h>
#include <flux/mm.h>

/* Read-only host MM feature query. Successful ioctl returns a bit mask. */
#define FLUX_DEV_IO_MM_FEATURES _IO(0x1000, 0x1c)


/* Construction-only: the child Flux mmap write lock protects this snapshot. */
#define FLUX_DEV_IO_PREPARE_FORK_FAULTS _IO(0x1000, 0x1b)
struct flux_prepare_fork_faults {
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
#define FLUX_DEV_IO_BIND_FORK_PROJECTION _IO(0x1000, 0x1d)
#define FLUX_DEV_IO_FLUSH_USER_MM _IO(0x1000, 0x1e)
#include <flux/projection.h>

#endif
