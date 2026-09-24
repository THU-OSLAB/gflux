#ifndef _ASM_X86_UINTR_H
#define _ASM_X86_UINTR_H

/* R0 builds the UINTR tail defined in uapi/gflux/abi.h; entry.S converts
 * it to Linux pt_regs. There is no hardware UINTR or host-signal backend.
 */
#ifndef __ASSEMBLY__

struct xregs_state;

struct gflux_irq_user_exit;
__noreturn void __ret_from_uintr_user_exit(struct gflux_irq_user_exit *context);
#ifdef CONFIG_GFLUX_MPK
__noreturn void __ret_from_uintr(struct pt_regs *regs,
				 unsigned int interrupted_pkru);
asmlinkage __noreturn void uintr_handler(struct pt_regs *regs,
					 unsigned int interrupted_pkru,
					 struct xregs_state *interrupted_xstate);
#else
__noreturn void __ret_from_uintr(struct pt_regs *regs);
asmlinkage __noreturn void uintr_handler(struct pt_regs *regs,
					 struct xregs_state *interrupted_xstate);
#endif

void gflux_uintr_send_ipi(int from, int to, int vector);
void gflux_uintr_send_uvec(int from, int to, int vector);

#endif /* !__ASSEMBLY__ */

#endif /* _ASM_X86_UINTR_H */
