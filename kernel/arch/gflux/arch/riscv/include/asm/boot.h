/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_FLUX_RISCV_BOOT_H
#define _ASM_FLUX_RISCV_BOOT_H

void flux_arch_init_ipi(int cpu);
void flux_arch_bootstrap_cpu(void);
void flux_arch_set_percpu(unsigned long offset);
void __noreturn flux_arch_start_kernel(void);
#ifdef CONFIG_SMP
void flux_arch_setup_secondary(int cpu);
void __noreturn flux_arch_start_secondary(int cpu, unsigned long stack);
#endif

#endif /* _ASM_FLUX_RISCV_BOOT_H */
