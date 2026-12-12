/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
#ifndef _GFLUX_HOST_OPS_H
#define _GFLUX_HOST_OPS_H

/* In-process callback contract between the host process and guest image. */
#include <gflux/linux/layout.h>

#define GFLUX_MEMORY_ADDR GFLUX_PHYS_BASE
#ifdef __KERNEL__
#include <linux/types.h>
#else
#include <stdbool.h>
#endif

/*
 * page_alloc() uses the low bits to preserve the existing NUMA node encoding
 * and reserves upper bits for allocation-type flags.
 */
#define GFLUX_PAGE_ALLOC_NODE_MASK   0x0000ffffU
#define GFLUX_PAGE_ALLOC_DMA         0x00010000U
#define GFLUX_PAGE_ALLOC_STATIC_HUGE 0x00020000U

#define GFLUX_PAGE_ALLOC_MAKE_FLAGS(node, flags) \
	(((node) & GFLUX_PAGE_ALLOC_NODE_MASK) | (flags))
#define GFLUX_PAGE_ALLOC_NODE(flags) ((flags) & GFLUX_PAGE_ALLOC_NODE_MASK)
#define GFLUX_PAGE_ALLOC_IS_DMA(flags) ((flags) & GFLUX_PAGE_ALLOC_DMA)

enum gflux_prot {
	GFLUX_PROT_NONE = 0,
	GFLUX_PROT_READ = 1,
	GFLUX_PROT_WRITE = 2,
	GFLUX_PROT_EXEC = 4,
};

/* The host owns diagnostics_fd for the lifetime of the guest image.
 * Callbacks are used only on the host mm during bootstrap and teardown.
 */
struct gflux_host_operations {
	int diagnostics_fd;
	/* Borrowed nonblocking signalfd for manager requests. */
	int control_fd;

	void (*thread_longjmp)(int cpu);

	void *(*mem_alloc)(unsigned long);
	void (*mem_free)(void *);
	void *(*page_alloc)(void *hint, unsigned long size, unsigned long align,
			    int flags);

};

struct gflux_host_info {
	const char *elf_interpreter;
	unsigned long hwcap, hwcap2;
	struct gflux_host_operations *ops;
	void (*main)(void *);
	int max_cpus;
	int nr_cpus;
	/* Optional output: the init task's encoded Linux wait status. */
	int *wait_status;
	/* Architectural counter frequency; zero when calibrated by the ISA. */
	unsigned long counter_hz;
};


#endif /* _GFLUX_HOST_OPS_H */
