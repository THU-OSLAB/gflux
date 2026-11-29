/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_GFLUX_X86_BOOT_H
#define _ASM_GFLUX_X86_BOOT_H

void gflux_arch_bootstrap_cpu(void);
void gflux_arch_set_percpu(unsigned long offset);
/* Linux-host x86 bootstrap stacks are shared with every execution mm. */
#define gflux_arch_start_kernel() start_kernel()
#define gflux_arch_start_secondary(cpu, stack) start_secondary(cpu)
#ifdef CONFIG_SMP
void gflux_arch_setup_secondary(int cpu);
#endif

#endif /* _ASM_GFLUX_X86_BOOT_H */
