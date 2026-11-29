/* SPDX-License-Identifier: GPL-2.0 */
/* Adapted from Linux v6.6 x86. The guest reads CPUID without linking the upstream x86 CPU layer. */
/*
 * CPUID-related helpers/definitions
 */

#ifndef _ASM_X86_CPUID_H
#define _ASM_X86_CPUID_H

#include <asm/string.h>

#define XSTATE_CPUID 0x0000000d

struct cpuid_regs {
	u32 eax, ebx, ecx, edx;
};

enum cpuid_regs_idx {
	CPUID_EAX = 0,
	CPUID_EBX,
	CPUID_ECX,
	CPUID_EDX,
};

static inline void hardware_cpuid(unsigned int *eax, unsigned int *ebx,
				unsigned int *ecx, unsigned int *edx)
{
	/* ecx is often an input as well as an output. */
	asm volatile("cpuid"
		     : "=a"(*eax), "=b"(*ebx), "=c"(*ecx), "=d"(*edx)
		     : "0"(*eax), "2"(*ecx)
		     : "memory");
}

#define hardware_cpuid_reg(reg)                                          \
	static inline unsigned int hardware_cpuid_##reg(unsigned int op) \
	{                                                              \
		unsigned int eax = op, ebx, ecx = 0, edx;              \
                                                                       \
		hardware_cpuid(&eax, &ebx, &ecx, &edx);                  \
                                                                       \
		return reg;                                            \
	}

/*
 * Hardware CPUID functions returning a single datum.
 */
hardware_cpuid_reg(eax) hardware_cpuid_reg(ebx) hardware_cpuid_reg(ecx)
	hardware_cpuid_reg(edx)

#define __cpuid hardware_cpuid

	/*
 * Generic CPUID function
 * clear %ecx since some cpus (Cyrix MII) do not set or clear %ecx
 * resulting in stale register contents being returned.
 */
	static inline void cpuid(unsigned int op, unsigned int *eax,
				 unsigned int *ebx, unsigned int *ecx,
				 unsigned int *edx)
{
	*eax = op;
	*ecx = 0;
	__cpuid(eax, ebx, ecx, edx);
}

/* Some CPUID calls want 'count' to be placed in ecx */
static inline void cpuid_count(unsigned int op, int count, unsigned int *eax,
			       unsigned int *ebx, unsigned int *ecx,
			       unsigned int *edx)
{
	*eax = op;
	*ecx = count;
	__cpuid(eax, ebx, ecx, edx);
}

/*
 * CPUID functions returning a single datum
 */
static inline unsigned int cpuid_eax(unsigned int op)
{
	unsigned int eax, ebx, ecx, edx;

	cpuid(op, &eax, &ebx, &ecx, &edx);

	return eax;
}

static inline unsigned int cpuid_ebx(unsigned int op)
{
	unsigned int eax, ebx, ecx, edx;

	cpuid(op, &eax, &ebx, &ecx, &edx);

	return ebx;
}

static inline unsigned int cpuid_ecx(unsigned int op)
{
	unsigned int eax, ebx, ecx, edx;

	cpuid(op, &eax, &ebx, &ecx, &edx);

	return ecx;
}

static inline unsigned int cpuid_edx(unsigned int op)
{
	unsigned int eax, ebx, ecx, edx;

	cpuid(op, &eax, &ebx, &ecx, &edx);

	return edx;
}

#endif /* _ASM_X86_CPUID_H */
