/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
#ifndef _FLUX_PROJECTION_H
#define _FLUX_PROJECTION_H

#define FLUX_PROJECTION_MAX_RANGES 4096U
struct flux_projection_range {
	unsigned long long start;
	unsigned long long end;
};

struct flux_bind_fork_projection {
	unsigned int proc_key;
	unsigned int nr_ranges;
	unsigned long long pgd;
	unsigned long long memory_start;
	unsigned long long memory_end;
	unsigned long long ranges;
};

_Static_assert(sizeof(struct flux_projection_range) == 16,
	       "flux_projection_range size");
_Static_assert(sizeof(struct flux_bind_fork_projection) == 40,
	       "flux_bind_fork_projection size");

/* Version 1 accepts only the existing four-level, base-page Flux PTE format. */
#define FLUX_PROJECTION_PT_PRESENT 0x001ULL
#define FLUX_PROJECTION_PT_HUGE 0x008ULL
#define FLUX_PROJECTION_PT_NONE 0x010ULL
#define FLUX_PROJECTION_PT_USER 0x040ULL
#define FLUX_PROJECTION_PT_XOL 0x004ULL
#define FLUX_PROJECTION_PT_EXEC 0x800ULL

#endif
