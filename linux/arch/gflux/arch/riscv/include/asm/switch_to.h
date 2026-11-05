/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_FLUX_RISCV_SWITCH_TO_H
#define _ASM_FLUX_RISCV_SWITCH_TO_H

struct task_struct;
struct task_struct *flux_switch_context(struct task_struct *prev,
					struct task_struct *next);
#define switch_to(prev, next, last) ((last) = flux_switch_context(prev, next))
void ret_from_fork_asm(void);
#endif
