#ifndef _ASM_GFLUX_IRQ_H
#define _ASM_GFLUX_IRQ_H

#define IRQ_STATUS_BITS (sizeof(long) * 8)
#define NR_IRQS ((int)(IRQ_STATUS_BITS * IRQ_STATUS_BITS))

#define GFLUX_IRQ_BASE (NR_IRQS - 128)
#define GFLUX_IRQ_IPI GFLUX_IRQ_BASE

#ifndef __ASSEMBLY__
struct pt_regs;
struct xregs_state;

struct gflux_irq_user_exit;
__noreturn void gflux_irq_exit_work(struct gflux_irq_user_exit *context);
#ifdef CONFIG_GFLUX_MPK
__noreturn void gflux_irq_return(struct pt_regs *regs,
				 unsigned int interrupted_pkru);
asmlinkage __noreturn void gflux_irq_handler(struct pt_regs *regs,
					 unsigned int interrupted_pkru,
					 struct xregs_state *interrupted_xstate);
#else
__noreturn void gflux_irq_return(struct pt_regs *regs);
asmlinkage __noreturn void gflux_irq_handler(struct pt_regs *regs,
					 struct xregs_state *interrupted_xstate);
#endif



#ifdef CONFIG_PCI_MSI
void gflux_handle_device_irq(unsigned int slot);
#else
static inline void gflux_handle_device_irq(unsigned int slot) { }
#endif
#endif

#endif
