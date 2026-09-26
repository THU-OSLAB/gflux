/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_GFLUX_MM_PROBE_H
#define _ASM_GFLUX_MM_PROBE_H

#include <linux/types.h>

enum gflux_mm_phase {
	GFLUX_MM_PROTECT,
	GFLUX_MM_REWRITE_WAIT,
	GFLUX_MM_REWRITE_HELD,
	GFLUX_MM_R0_FENCE,
	GFLUX_MM_FORK_WAIT,
	GFLUX_MM_FORK_MMAP,
	GFLUX_MM_FORK_UACCESS,
	GFLUX_MM_FORK_REGISTER,
	GFLUX_MM_FORK_REWRITE,
	GFLUX_MM_FORK_RETURN,
	GFLUX_MM_FORK_RUNTIME,
	GFLUX_MM_FORK_PTE,
	GFLUX_MM_PHASE_COUNT,
};

#ifdef CONFIG_GFLUX_MM_PROBE
#include <linux/compiler.h>

extern bool gflux_mm_probe_enabled;
static __always_inline u64 gflux_mm_probe_clock(void)
{
	u32 lo, hi;

	asm volatile("lfence; rdtsc; lfence" : "=a"(lo), "=d"(hi) : : "memory");
	return ((u64)hi << 32) | lo;
}
static __always_inline u64 gflux_mm_probe_begin(void)
{
	return READ_ONCE(gflux_mm_probe_enabled) ? gflux_mm_probe_clock() : 0;
}
void gflux_mm_probe_end(enum gflux_mm_phase phase, u64 start);
void gflux_mm_probe_fence_end(u64 stamp, unsigned long start, unsigned long end);
#else
static inline u64 gflux_mm_probe_begin(void) { return 0; }
static inline void gflux_mm_probe_end(enum gflux_mm_phase phase, u64 start) { }
static inline void gflux_mm_probe_fence_end(u64 stamp, unsigned long start, unsigned long end) { }
#endif

#endif
