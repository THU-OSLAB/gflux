/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_FLUX_RISCV_TIMEX_H
#define _ASM_FLUX_RISCV_TIMEX_H

#include <asm/timer.h>

typedef unsigned long cycles_t;
static inline cycles_t get_cycles(void)
{
	/* Use the registered user counter, including from interrupt context. */
	return flux_riscv_read_time();
}

#define random_get_entropy() get_cycles()
#endif
