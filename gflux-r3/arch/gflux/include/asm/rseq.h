/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_GFLUX_RSEQ_H
#define _ASM_GFLUX_RSEQ_H
#include <linux/types.h>

struct task_struct;
struct pt_regs;

bool gflux_rseq_inactive_notify(struct task_struct *task, struct pt_regs *regs);

#endif
