#ifndef _ASM_GFLUX_IRQ_H
#define _ASM_GFLUX_IRQ_H

#define IRQ_STATUS_BITS (sizeof(long) * 8)
#define NR_IRQS ((int)(IRQ_STATUS_BITS * IRQ_STATUS_BITS))

#ifdef CONFIG_GFLUX_HOST_LINUX
#define GFLUX_IRQ_BASE (NR_IRQS - 128)
#define GFLUX_IRQ_IPI GFLUX_IRQ_BASE

/* Hardware frame and stack contract shared by real and synthetic IRQ. */
#define GFLUX_IRQ_FRAME_QWORDS 4
#define GFLUX_IRQ_FRAME_BYTES (GFLUX_IRQ_FRAME_QWORDS * 8)
#define GFLUX_IRQ_SYSV_REDZONE 128
#define GFLUX_IRQ_ENTRY_SCRATCH 32
/* The staged entry frame stays 16-byte aligned. */
#define GFLUX_IRQ_SIGNAL_FRAME_BYTES \
	(GFLUX_IRQ_FRAME_BYTES + GFLUX_IRQ_ENTRY_SCRATCH + 16)
/* Ordinary kernel-fault return words remain live with IRQ mask enabled. */
#define GFLUX_IRQ_RETURN_SCRATCH 32
#define GFLUX_IRQ_STACK_ADJUST \
	(GFLUX_IRQ_SYSV_REDZONE + GFLUX_IRQ_RETURN_SCRATCH + \
	 GFLUX_IRQ_ENTRY_SCRATCH)

#ifdef __ASSEMBLY__
#define GFLUX_IRQ_SIGNAL_VECTOR 2
#endif

#ifndef __ASSEMBLY__

#endif /* !__ASSEMBLY__ */
#else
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

#endif
