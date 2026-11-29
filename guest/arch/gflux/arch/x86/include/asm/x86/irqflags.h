/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _X86_IRQFLAGS_H_
#define _X86_IRQFLAGS_H_

#include <asm/x86/processor-flags.h>

#ifndef __ASSEMBLY__

#include <asm/host_irq.h>

static __always_inline unsigned long native_save_flags(void)
{
	return flux_host_irq_flags();
}

static __always_inline void native_irq_enable(void)
{
	flux_host_irq_enable();
}

static __always_inline void native_irq_disable(void)
{
	flux_host_irq_save();
}

static __always_inline unsigned long arch_local_save_flags(void)
{
	return native_save_flags();
}

static __always_inline void arch_local_irq_disable(void)
{
	native_irq_disable();
}

static __always_inline void arch_local_irq_enable(void)
{
	native_irq_enable();
}

static __always_inline int arch_irqs_disabled_flags(unsigned long flags)
{
	return flags == 0;
}

static __always_inline int arch_irqs_disabled(void)
{
	unsigned long flags = arch_local_save_flags();

	return arch_irqs_disabled_flags(flags);
}

static __always_inline unsigned long arch_local_irq_save(void)
{
	return flux_host_irq_save();
}

static __always_inline void arch_local_irq_restore(unsigned long flags)
{
	if (!arch_irqs_disabled_flags(flags))
		arch_local_irq_enable();
	else
		arch_local_irq_disable();
}


#endif /* !__ASSEMBLY__ */

#endif
