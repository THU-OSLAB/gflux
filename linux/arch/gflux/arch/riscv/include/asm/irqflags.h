/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_FLUX_RISCV_IRQFLAGS_H
#define _ASM_FLUX_RISCV_IRQFLAGS_H

#include <flux/arch/riscv/gate.h>

#ifndef __ASSEMBLY__
static inline unsigned long arch_local_save_flags(void)
{
	unsigned long value;

	asm volatile("csrr %0, %1" : "=r"(value) : "i"(FLUX_CSR_USTATUS));
	return value;
}

static inline void arch_local_irq_disable(void)
{
	asm volatile("csrci %0, %1"
		     :
		     : "i"(FLUX_CSR_USTATUS), "i"(FLUX_USTATUS_UIE)
		     : "memory");
}

static inline void arch_local_irq_enable(void)
{
	asm volatile("csrsi %0, %1"
		     :
		     : "i"(FLUX_CSR_USTATUS), "i"(FLUX_USTATUS_UIE)
		     : "memory");
}

static inline unsigned long arch_local_irq_save(void)
{
	unsigned long value;

	asm volatile("csrrci %0, %1, %2"
		     : "=r"(value)
		     : "i"(FLUX_CSR_USTATUS), "i"(FLUX_USTATUS_UIE)
		     : "memory");
	return value;
}

#define arch_irqs_disabled_flags(flags) (!((flags) & FLUX_USTATUS_UIE))
#define arch_irqs_disabled() arch_irqs_disabled_flags(arch_local_save_flags())
static inline void arch_local_irq_restore(unsigned long flags)
{
	if (flags & FLUX_USTATUS_UIE)
		arch_local_irq_enable();
	else
		arch_local_irq_disable();
}
#endif
#endif
