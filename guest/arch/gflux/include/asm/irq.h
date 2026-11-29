#ifndef _ASM_GFLUX_IRQ_H
#define _ASM_GFLUX_IRQ_H

#define IRQ_STATUS_BITS (sizeof(long) * 8)
#define NR_IRQS ((int)(IRQ_STATUS_BITS * IRQ_STATUS_BITS))

#ifdef CONFIG_GFLUX_HOST_LINUX
#define FLUX_IRQ_BASE (NR_IRQS - 128)
#define FLUX_IRQ_IPI FLUX_IRQ_BASE

/* Hardware frame and stack contract shared by real and synthetic IRQ. */
#define FLUX_IRQ_FRAME_QWORDS 4
#define FLUX_IRQ_FRAME_BYTES (FLUX_IRQ_FRAME_QWORDS * 8)
#define FLUX_IRQ_SYSV_REDZONE 128
#define FLUX_IRQ_ENTRY_SCRATCH 32
/* The staged entry frame stays 16-byte aligned. */
#define FLUX_IRQ_SIGNAL_FRAME_BYTES \
	(FLUX_IRQ_FRAME_BYTES + FLUX_IRQ_ENTRY_SCRATCH + 16)
/* Ordinary kernel-fault return words remain live with IRQ mask enabled. */
#define FLUX_IRQ_RETURN_SCRATCH 32
#define FLUX_IRQ_STACK_ADJUST \
	(FLUX_IRQ_SYSV_REDZONE + FLUX_IRQ_RETURN_SCRATCH + \
	 FLUX_IRQ_ENTRY_SCRATCH)

#ifdef __ASSEMBLY__
#define FLUX_IRQ_SIGNAL_VECTOR 2
#endif

#ifndef __ASSEMBLY__

/*
 * Tag the vector word of a software-built IRQ frame.  UIRET consumes only
 * the following RIP/RFLAGS/RSP words, so this does not alter return state.
 */
#define FLUX_IRQ_STAGED_FLAG (1ULL << 63)
/* Internal dispatch marker outside the hardware and kmod vector ranges. */
#define FLUX_WORKER_IRQ_DRAIN 256

/**
 * flux_irq_entry_state - state of the CPU at the time of a IRQ.
 *
 * This structure is used to save the state of the CPU when a IRQ
 * is delivered. The state is saved on the stack and passed to the
 * flux_irq_entry function. The layout of this structure must be the
 * same as the layout of struct pt_regs.
 *
 *    _________  <- RSP @ IRQ
 *   |---------| <- 16B align
 *   | holdRSP |
 *   | RFLAGS  |
 *   | RIP     | <- RSP @ UIRET
 *   | UIRRV   | <- RSP @ __irq_entry
 *   |---------|
 *   | rax~r15 | <- flux_irq_entry_state
 *   |---------| <- 64B align
 *   | xstate  |    PAGE_SIZE bytes
 *   |---------| <- RSP before calling flux_irq_entry
 *   | retaddr |
 *   |_________| <- RSP @ flux_irq_entry
 */

struct xregs_state;

void __flux_irq_entry(void);
struct flux_user_irq_fault;
__noreturn void __ret_from_user_irq_exit(struct flux_user_irq_fault *context);
__noreturn void __ret_from_kernel_irq_fault(void *context);
__noreturn void __ret_from_kernel_fault(struct pt_regs *regs);
__noreturn void __ret_from_irq(struct pt_regs *regs);
asmlinkage __noreturn void flux_irq_dispatch(struct pt_regs *regs,
					 struct xregs_state *interrupted_xstate);

struct sigcontext;
struct ucontext;
void flux_stage_user_irq(struct ucontext *uc, unsigned long top,
			       unsigned long host_tls, u64 vector);
bool flux_prepare_user_irq(struct ucontext *uc, u64 vector, bool page_fault);
asmlinkage __noreturn void flux_user_irq_entry(void);
asmlinkage __noreturn void flux_resume_user_irq(struct pt_regs *regs, unsigned long fsbase);
bool flux_try_kernel_irq(struct sigcontext *sc, u64 vector);
void flux_send_ipi(int from, int to, int vector);
void flux_irq_post(int from, int to, int vector);
void flux_defer_signal_delivery(int cpu);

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
