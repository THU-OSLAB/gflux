/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_FLUX_RISCV_PERCPU_H
#define _ASM_FLUX_RISCV_PERCPU_H

#include <flux/arch/riscv/gate.h>
#ifndef __ASSEMBLY__
static inline unsigned long flux_cpu_offset(void)
{
	unsigned long offset;

	/* tls_pcpu.cpu_offset is the first word of the reserved s11 base. */
	asm volatile("ld %0, 0(s11)" : "=r"(offset) : : "memory");
	return offset;
}

#define __my_cpu_offset flux_cpu_offset()
#endif
#include <asm-generic/percpu.h>
#ifdef CONFIG_SMP
#define DECLARE_EARLY_PER_CPU(type, name) \
	DECLARE_PER_CPU(type, name);      \
	extern type *name##_early_ptr;    \
	extern type name##_early_map[]
#define DEFINE_EARLY_PER_CPU(type, name, init)        \
	DEFINE_PER_CPU(type, name) = init;            \
	type name##_early_map[NR_CPUS] __initdata = { \
		[0 ... NR_CPUS - 1] = init,           \
	};                                            \
	type *name##_early_ptr __refdata = name##_early_map
#define early_per_cpu(name, cpu)                               \
	(*({                                                   \
		typeof(name##_early_ptr) __early =             \
			smp_load_acquire(&name##_early_ptr);   \
		__early ? &__early[cpu] : &per_cpu(name, cpu); \
	}))
#else
#define DECLARE_EARLY_PER_CPU(type, name) DECLARE_PER_CPU(type, name)
#define DEFINE_EARLY_PER_CPU(type, name, init) DEFINE_PER_CPU(type, name) = init
#define early_per_cpu(name, cpu) per_cpu(name, cpu)
#endif
#endif
