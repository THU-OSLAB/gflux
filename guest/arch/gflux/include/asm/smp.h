/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_GFLUX_SMP_H
#define _ASM_GFLUX_SMP_H

#ifndef __ASSEMBLY__

#include <asm/current.h>

#ifdef CONFIG_GFLUX_HOST_UOS
#include <asm/host_smp.h>
#endif

#ifdef CONFIG_SMP

struct task_struct;
struct cpumask;

extern void smp_prepare_cpus(unsigned int max_cpus);

extern int __cpu_up(unsigned int cpu, struct task_struct *idle);
static inline void smp_send_stop(void)
{
}
static inline void smp_cpus_done(unsigned int max_cpus)
{
}

extern void arch_smp_send_reschedule(int cpu);
extern void arch_send_call_function_single_ipi(int cpu);
extern void arch_send_call_function_ipi_mask(const struct cpumask *mask);

extern int gflux_ipi_init(void);

/*
 * This function is needed by all SMP systems. It must _always_ be valid
 * from the initial startup.
 */
#define raw_smp_processor_id() this_cpu_read(tls_pcpu.cpu_number)
#define __smp_processor_id() __this_cpu_read(tls_pcpu.cpu_number)

void __noreturn start_secondary(int cpu);

#endif /* CONFIG_SMP */

void gflux_tick_broadcast(int cpu);
void gflux_shutdown(int cpu);
void gflux_cpu_exit(void);

#endif /* !__ASSEMBLY__ */

#endif /* _ASM_GFLUX_SMP_H */
