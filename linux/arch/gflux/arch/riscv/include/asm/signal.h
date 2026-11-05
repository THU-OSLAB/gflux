/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_FLUX_RISCV_SIGNAL_H
#define _ASM_FLUX_RISCV_SIGNAL_H

#include <uapi/asm/signal.h>
#include <uapi/asm/siginfo.h>

struct pt_regs;
struct task_struct;

int flux_riscv_queue_host_signal(int signal, const siginfo_t *info);
void flux_riscv_deliver_host_signals(void);
void flux_signal_register_init_task(struct task_struct *task);
void flux_signal_unregister_init_task(struct task_struct *task);

#ifdef CONFIG_GFLUX_RUNC
int flux_exec_init(void);
void flux_exec_wake(void);
void flux_exec_record_init_status(int status);
#else
static inline int flux_exec_init(void)
{
	return 0;
}

static inline void flux_exec_wake(void)
{
}

static inline void flux_exec_record_init_status(int status)
{
}
#endif

void flux_riscv_fault_entry(void);
void flux_riscv_fault(struct pt_regs *regs);

#endif
