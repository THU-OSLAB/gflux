/* SPDX-License-Identifier: GPL-2.0 */
/* The guest IRQ mask is virtual; upstream x86 CLI/STI would not change it. */
#ifndef _X86_IRQFLAGS_H_
#define _X86_IRQFLAGS_H_

#include <asm/processor-flags.h>

#ifdef CONFIG_GFLUX_HOST_LINUX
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
#else
#ifndef __ASSEMBLY__

#include <asm/notify.h>

/*
 * The symbol is defined with DEFINE_PER_CPU_SHARED_ALIGNED in gflux_irq.c.
 * Use Linux's existing GS offset directly, without including percpu.h here:
 * generic percpu/preemption headers themselves depend on irqflags.h.
 * The boot path must initialize r3 GS before executing Linux code, as gFlux
 * already requires for current/task and its other per-CPU variables.
 */
static __always_inline struct gflux_notify_state *gflux_current_notify(void)
{
	struct gflux_notify_state *notify;

#ifdef CONFIG_SMP
	asm volatile("movq $gflux_irq_state, %0\n\t"
		     "addq %%gs:this_cpu_off, %0"
#else
	asm volatile("leaq gflux_irq_state(%%rip), %0"
#endif
		     : "=r"(notify) : : "memory", "cc");
	return notify;
}

static __always_inline unsigned long native_save_flags(void)
{
	return gflux_irq_flags(gflux_current_notify());
}

static __always_inline void native_irq_enable(void)
{
	gflux_irq_enable(gflux_current_notify());
}

static __always_inline void native_irq_disable(void)
{
	gflux_notify_disable(gflux_current_notify());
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
	return gflux_irq_save(gflux_current_notify());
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

#endif
