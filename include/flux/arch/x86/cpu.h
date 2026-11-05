/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _FLUX_X86_CPU_H
#define _FLUX_X86_CPU_H

#define VDSO_CPUNODE_BITS 12
#define VDSO_CPUNODE_MASK 0xfff

static __always_inline int fast_get_cpu(void)
{
	unsigned int eax, ecx, edx;
	asm volatile("rdtscp" : "=a"(eax), "=d"(edx), "=c"(ecx));
	return ecx & VDSO_CPUNODE_MASK;
}

static __always_inline int fast_get_node(void)
{
	unsigned int eax, ecx, edx;
	asm volatile("rdtscp" : "=a"(eax), "=d"(edx), "=c"(ecx));
	return ecx >> VDSO_CPUNODE_BITS;
}

static inline unsigned long now_tsc(void)
{
	unsigned int lo, hi;

	asm volatile("rdtscp" : "=a"(lo), "=d"(hi)::"rcx");
	return ((unsigned long)hi << 32) | lo;
}

#endif /* _FLUX_X86_CPU_H */
