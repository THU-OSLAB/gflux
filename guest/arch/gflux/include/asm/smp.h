/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_GFLUX_SMP_H
#define _ASM_GFLUX_SMP_H

#ifdef CONFIG_GFLUX_HOST_LINUX
#ifndef __ASSEMBLY__

#include <asm/current.h>
#include <asm/cpu.h>
#include <gflux/linux/host_ops.h>

extern char **early_debug_buf;
#define gflux_debug_buf early_debug_buf[get_host_cpu_id()]
#define gflux_debug(fmt, ...)                                          \
	do {                                                         \
		sprintf(gflux_debug_buf, "[%2d] <gflux kernel>: " fmt,   \
			get_host_cpu_id(), ##__VA_ARGS__);           \
		gflux_ops_print(gflux_debug_buf, strlen(gflux_debug_buf)); \
	} while (0)
#define gflux_bug(fmt, ...)                                                    \
	do {                                                                 \
		printk("[%2d] gflux: " fmt, get_host_cpu_id(), ##__VA_ARGS__); \
		BUG();                                                       \
	} while (0)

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

/*
 * This function is needed by all SMP systems. It must _always_ be valid
 * from the initial startup.
 */
#define raw_smp_processor_id() this_cpu_read(tls_pcpu.cpu_number)
#define __smp_processor_id() __this_cpu_read(tls_pcpu.cpu_number)

extern void smp_init_cpus(void);

void __noreturn start_secondary(int cpu);

void gflux_tick_broadcast(int cpu);
void gflux_shutdown(int cpu);
void gflux_cpu_exit(void);
void gflux_cpu_clock_init(int cpu);

extern int gflux_ipi_init(void);

#include <asm/clock.h>

#else

void gflux_tick_broadcast(int cpu);
void gflux_shutdown(int cpu);
void gflux_cpu_exit(void);
void gflux_cpu_clock_init(int cpu);
#endif /* CONFIG_SMP */

extern void gflux_may_change_sched_class(struct task_struct *p);

extern int gflux_timer_irq_init(void);

#endif /* !__ASSEMBLY__ */
#else
#ifndef __ASSEMBLY__

#include <asm/current.h>
#include <asm/cpu.h>

#ifdef CONFIG_SMP

struct task_struct;
struct cpumask;

/*
 * Cache-local activation can avoid an early wake-list IPI while the wakee
 * is retiring from its old CPU. Keep the scheduler's on_cpu acquire wait,
 * runqueue locking, affinity checks and cross-cache wake-list policy.
 */
#define arch_ttwu_queue_same_cache arch_ttwu_queue_same_cache
static __always_inline bool arch_ttwu_queue_same_cache(void)
{
	return false;
}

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

/*
 * This function is needed by all SMP systems. It must _always_ be valid
 * from the initial startup.
 */
#define raw_smp_processor_id() this_cpu_read(tls_pcpu.cpu_number)
#define __smp_processor_id() __this_cpu_read(tls_pcpu.cpu_number)

extern void smp_init_cpus(void);

void __noreturn start_secondary(int cpu);

void gflux_tick_broadcast(int cpu);
void gflux_shutdown(int cpu);
void gflux_cpu_exit(void);

extern int gflux_ipi_init(void);

static inline u64 now_tsc(void)
{
	u32 lo, hi;
	barrier();
	asm volatile("rdtscp" : "=a"(lo), "=d"(hi)::"rcx");
	barrier();
	return ((u64)hi << 32) | lo;
}

#else

void gflux_tick_broadcast(int cpu);
void gflux_shutdown(int cpu);
void gflux_cpu_exit(void);
#endif /* CONFIG_SMP */

extern void gflux_may_change_sched_class(struct task_struct *p);


#endif /* !__ASSEMBLY__ */
#endif

#endif /* _ASM_X86_SMP_H */
