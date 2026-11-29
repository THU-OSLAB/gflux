/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_GFLUX_X86_CLOCK_H
#define _ASM_GFLUX_X86_CLOCK_H

static inline u64 now_tsc(void)
{
	u32 lo, hi;
	barrier();
	asm volatile("rdtscp" : "=a"(lo), "=d"(hi)::"rcx");
	barrier();
	return ((u64)hi << 32) | lo;
}

#endif /* _ASM_GFLUX_X86_CLOCK_H */
