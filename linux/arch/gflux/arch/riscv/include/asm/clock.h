/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_FLUX_RISCV_CLOCK_H
#define _ASM_FLUX_RISCV_CLOCK_H

static inline u64 now_tsc(void)
{
	u64 value;
	asm volatile("rdtime %0" : "=r"(value));
	return value;
}
#endif
