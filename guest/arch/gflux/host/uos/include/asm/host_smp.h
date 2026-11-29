/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_GFLUX_HOST_SMP_H
#define _ASM_GFLUX_HOST_SMP_H

#ifdef CONFIG_SMP
/*
 * Cache-local activation can avoid an early wake-list IPI while the wakee
 * is retiring from its old CPU. Keep the scheduler's on_cpu acquire wait,
 * runqueue locking, affinity checks and cross-cache wake-list policy.
 */
#define arch_ttwu_queue_same_cache arch_ttwu_queue_same_cache
static __always_inline bool arch_ttwu_queue_same_cache(void)
{
	return false;
}

extern int gflux_ipi_init(void);

static inline u64 now_tsc(void)
{
	u32 lo, hi;
	barrier();
	asm volatile("rdtscp" : "=a"(lo), "=d"(hi)::"rcx");
	barrier();
	return ((u64)hi << 32) | lo;
}
#endif

#endif /* _ASM_GFLUX_HOST_SMP_H */
