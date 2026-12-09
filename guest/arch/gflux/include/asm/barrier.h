/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_GFLUX_BARRIER_H
#define _ASM_GFLUX_BARRIER_H

#include_next <asm/barrier.h>

/* A guest mm switch need not write CR3, so keep the generic ordering. */
#undef smp_mb__after_switch_mm
static inline void smp_mb__after_switch_mm(void)
{
	smp_mb();
}

/* Guest text is not processed by the upstream alternatives patcher. */
#undef barrier_nospec

/* The guest uses the unsigned-long mask from Linux v6.6. */
#undef array_index_mask_nospec
static inline unsigned long array_index_mask_nospec(unsigned long index,
		unsigned long size)
{
	unsigned long mask;

	asm volatile ("cmp %1,%2; sbb %0,%0;"
			:"=r" (mask)
			:"g"(size),"r" (index)
			:"cc");
	return mask;
}

/* Override the default implementation from linux/nospec.h. */
#define array_index_mask_nospec array_index_mask_nospec

#endif
