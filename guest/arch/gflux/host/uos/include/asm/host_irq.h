/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_GFLUX_HOST_IRQ_H
#define _ASM_GFLUX_HOST_IRQ_H

#ifndef __ASSEMBLY__
struct pt_regs;
struct xregs_state;
struct irq_desc;

/* Permanent descriptor for the per-CPU timer, published before activation. */
extern struct irq_desc *gflux_timer_desc;

/* Host notification entry, implemented by the architecture assembly. */
void gflux_irq_entry(void);

asmlinkage __noreturn void gflux_irq_handler(struct pt_regs *regs,
					 struct xregs_state *interrupted_xstate);
#ifdef CONFIG_PCI_MSI
void gflux_handle_device_irq(unsigned int slot);
#endif
#endif

#endif /* _ASM_GFLUX_HOST_IRQ_H */
