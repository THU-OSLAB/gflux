/* SPDX-License-Identifier: GPL-2.0 */
/* The guest IRQ mask is virtual; upstream x86 CLI/STI would not change it. */
#ifndef _X86_IRQFLAGS_H_
#define _X86_IRQFLAGS_H_

#include <asm/processor-flags.h>

#ifndef __ASSEMBLY__

/* Guest interrupts are events in the thread state page; see kernel/switcher.c. */
unsigned long arch_local_save_flags(void);
void arch_local_irq_disable(void);
void arch_local_irq_enable(void);

static __always_inline int arch_irqs_disabled_flags(unsigned long flags)
{
	return flags == 0;
}

static __always_inline int arch_irqs_disabled(void)
{
	return arch_irqs_disabled_flags(arch_local_save_flags());
}

static __always_inline unsigned long arch_local_irq_save(void)
{
	unsigned long flags = arch_local_save_flags();

	arch_local_irq_disable();
	return flags;
}

static __always_inline void arch_local_irq_restore(unsigned long flags)
{
	if (arch_irqs_disabled_flags(flags))
		arch_local_irq_disable();
	else
		arch_local_irq_enable();
}

#endif /* !__ASSEMBLY__ */

#endif
