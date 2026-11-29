/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
#ifndef _FLUX_HOST_OPS_H
#define _FLUX_HOST_OPS_H

/* In-process callback contract between the host process and guest image. */
#include <gflux/linux/layout.h>

#define FLUX_MEMORY_ADDR FLUX_PHYS_BASE
#ifdef __KERNEL__
#include <linux/types.h>
#else
#include <stdbool.h>
#endif

/*
 * page_alloc() uses the low bits to preserve the existing NUMA node encoding
 * and reserves upper bits for allocation-type flags.
 */
#define FLUX_PAGE_ALLOC_NODE_MASK   0x0000ffffU
#define FLUX_PAGE_ALLOC_DMA         0x00010000U
#define FLUX_PAGE_ALLOC_STATIC_HUGE 0x00020000U

#define FLUX_PAGE_ALLOC_MAKE_FLAGS(node, flags) \
	(((node) & FLUX_PAGE_ALLOC_NODE_MASK) | (flags))
#define FLUX_PAGE_ALLOC_NODE(flags) ((flags) & FLUX_PAGE_ALLOC_NODE_MASK)
#define FLUX_PAGE_ALLOC_IS_DMA(flags) ((flags) & FLUX_PAGE_ALLOC_DMA)

/* Opaque objects are owned by the host process. */
struct flux_timer_args {
	int cpu;
	int oneshot;
};
enum flux_prot {
	FLUX_PROT_NONE = 0,
	FLUX_PROT_READ = 1,
	FLUX_PROT_WRITE = 2,
	FLUX_PROT_EXEC = 4,
};

/* Guest calls that need host process allocation, timers, or nonlocal exit. */
struct flux_host_operations {
	void (*print)(const char *str, int len);
	void (*panic)(void);

	void (*thread_longjmp)(int cpu);

	void *(*mem_alloc)(unsigned long);
	void (*mem_free)(void *);
	void *(*page_alloc)(void *hint, unsigned long size, unsigned long align,
			    int flags);

	void *(*timer_alloc)(struct flux_timer_args *args);
	int (*timer_set_oneshot)(void *timer, unsigned long delta);
};

struct flux_host_info {
	const char *elf_interpreter;
	unsigned long hwcap, hwcap2;
	struct flux_host_operations *ops;
	int *irq_endpoints;
	void (*main)(void *);
	unsigned long *fsbases;
	int max_cpus;
	int nr_cpus;
	/* Optional output: the init task's encoded Linux wait status. */
	int *wait_status;
	/* Architectural counter frequency; zero when calibrated by the ISA. */
	unsigned long counter_hz;
};

/* Slots match struct gflux_rodata in asm/runtime.h. */
struct flux_rodata {
	void *syscall_fast;
	void *syscall;
	void *syscall_gate;
	void *syscall_sigreturn_nostack;
} __attribute__((__aligned__(4096)));

#define FLUX_RODATA_HEADER_SIZE 4096

#endif /* _FLUX_HOST_OPS_H */
