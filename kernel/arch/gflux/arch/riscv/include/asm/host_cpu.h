/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_FLUX_RISCV_HOST_CPU_H
#define _ASM_FLUX_RISCV_HOST_CPU_H
long flux_host_flush_icache(unsigned long start, unsigned long end,
			    unsigned long flags);
#endif
