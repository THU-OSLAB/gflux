/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_FLUX_RISCV_UINTR_H
#define _ASM_FLUX_RISCV_UINTR_H

#include <asm/ptrace.h>
void flux_riscv_ipi(int vector);
void flux_riscv_interrupt(struct pt_regs *regs);
void flux_uintr_send_ipi(int from, int to, int vector);
void flux_uintr_send_uvec(int from, int to, int vector);
void flux_uintr_defer_signal_delivery(int cpu);
extern int uintr_timer_irq;
#endif
