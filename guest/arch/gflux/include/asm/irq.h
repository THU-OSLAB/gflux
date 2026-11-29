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

/*
 * Tag the vector word of a software-built IRQ frame.  UIRET consumes only
 * the following RIP/RFLAGS/RSP words, so this does not alter return state.
 */
#define GFLUX_IRQ_STAGED_FLAG (1ULL << 63)
/* Internal dispatch marker outside the hardware and kmod vector ranges. */
#define GFLUX_THREAD_IRQ_DRAIN 256

/**
 * gflux_irq_entry_state - state of the CPU at the time of a IRQ.
 *
 * This structure is used to save the state of the CPU when a IRQ
 * is delivered. The state is saved on the stack and passed to the
 * gflux_irq_entry function. The layout of this structure must be the
 * same as the layout of struct pt_regs.
 *
 *    _________  <- RSP @ IRQ
 *   |---------| <- 16B align
 *   | holdRSP |
 *   | RFLAGS  |
 *   | RIP     | <- RSP @ UIRET
 *   | UIRRV   | <- RSP @ __irq_entry
 *   |---------|
 *   | rax~r15 | <- gflux_irq_entry_state
 *   |---------| <- 64B align
 *   | xstate  |    PAGE_SIZE bytes
 *   |---------| <- RSP before calling gflux_irq_entry
 *   | retaddr |
 *   |_________| <- RSP @ gflux_irq_entry
 */

struct xregs_state;

void __gflux_irq_entry(void);
struct gflux_user_irq_fault;
__noreturn void __ret_from_user_irq_exit(struct gflux_user_irq_fault *context);
__noreturn void __ret_from_kernel_irq_fault(void *context);
__noreturn void __ret_from_kernel_fault(struct pt_regs *regs);
__noreturn void __ret_from_irq(struct pt_regs *regs);
asmlinkage __noreturn void gflux_irq_dispatch(struct pt_regs *regs,
					 struct xregs_state *interrupted_xstate);

struct sigcontext;
struct ucontext;
void gflux_stage_user_irq(struct ucontext *uc, unsigned long top,
			       unsigned long host_tls, u64 vector);
bool gflux_prepare_user_irq(struct ucontext *uc, u64 vector, bool page_fault);
asmlinkage __noreturn void gflux_user_irq_entry(void);
asmlinkage __noreturn void gflux_resume_user_irq(struct pt_regs *regs, unsigned long fsbase);
bool gflux_try_kernel_irq(struct sigcontext *sc, u64 vector);
void gflux_send_ipi(int from, int to, int vector);
void gflux_irq_post(int from, int to, int vector);
void gflux_defer_signal_delivery(int cpu);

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
