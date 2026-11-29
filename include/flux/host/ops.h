/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
#ifndef _FLUX_HOST_OPS_H
#define _FLUX_HOST_OPS_H

/* In-process callback contract, not a privileged-call wire ABI. */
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

/* Opaque objects are owned by the selected host backend. */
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

/*
 * Calls that still require the selected runtime's allocator or nonlocal exit.
 * ISA timers and host syscalls use static backends.
 */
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

#endif /* _FLUX_HOST_OPS_H */
