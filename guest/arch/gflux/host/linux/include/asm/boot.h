/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_GFLUX_X86_BOOT_H
#define _ASM_GFLUX_X86_BOOT_H

#ifdef CONFIG_RING2
void __noreturn gflux_arch_start_kernel(void);
void __noreturn gflux_arch_start_secondary(int cpu, unsigned long stack);
#else
#define gflux_arch_start_kernel() start_kernel()
#define gflux_arch_start_secondary(cpu, stack) start_secondary(cpu)
#endif

#ifdef CONFIG_SMP
void gflux_arch_setup_secondary(int cpu);
#endif

#endif /* _ASM_GFLUX_X86_BOOT_H */
