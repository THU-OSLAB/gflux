/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _FLUX_RISCV_CPU_H
#define _FLUX_RISCV_CPU_H

#include <sys/syscall.h>
#include <unistd.h>
static inline int fast_get_cpu(void)
{
	unsigned int cpu = 0;
	(void)syscall(SYS_getcpu, &cpu, NULL, NULL);
	return cpu;
}

static inline int fast_get_node(void)
{
	return 0;
}

static inline unsigned long now_tsc(void)
{
	unsigned long cycles;

	asm volatile("rdtime %0" : "=r"(cycles));
	return cycles;
}
#endif
