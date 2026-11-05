/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_FLUX_RISCV_ENTRY_COMMON_H
#define _ASM_FLUX_RISCV_ENTRY_COMMON_H

struct pt_regs;

void flux_return_user(struct pt_regs *regs) __noreturn;
void flux_riscv_finish_call(void);

/* Full register/IRQ exits use the generic exit-work loop before URET. */
#endif
