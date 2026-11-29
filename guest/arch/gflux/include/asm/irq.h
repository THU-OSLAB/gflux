#ifndef _ASM_GFLUX_IRQ_H
#define _ASM_GFLUX_IRQ_H

#define IRQ_STATUS_BITS (sizeof(long) * 8)
#define NR_IRQS ((int)(IRQ_STATUS_BITS * IRQ_STATUS_BITS))

/* Fixed Linux IRQ descriptor among otherwise dynamically allocated IRQs.
 * This is neither a software notification bit nor an x86 IDT vector.
 */
#define GFLUX_IRQ_IPI (NR_IRQS - 128)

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
#else
static inline void gflux_handle_device_irq(unsigned int slot) { }
#endif
#endif

#endif
