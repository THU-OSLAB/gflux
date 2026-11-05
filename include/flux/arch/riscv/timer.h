/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _FLUX_RISCV_TIMER_H
#define _FLUX_RISCV_TIMER_H

/* UTIME and UTIMER share a counter domain; frequency is boot metadata. */
static inline unsigned long flux_riscv_read_time(void)
{
	unsigned long ticks;

	asm volatile("csrr %0, 0xcc0" : "=r"(ticks));
	return ticks;
}

static inline void flux_riscv_timer_arm(unsigned long deadline)
{
	asm volatile("csrw 0x801, zero\n\tcsrw 0x800, %0"
		     : : "r"(deadline) : "memory");
}

static inline void flux_riscv_timer_stop(void)
{
	unsigned long off = ~0UL;

	asm volatile("csrw 0x800, %0" : : "r"(off) : "memory");
}
#endif
