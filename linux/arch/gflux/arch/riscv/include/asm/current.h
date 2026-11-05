/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_FLUX_RISCV_CURRENT_H
#define _ASM_FLUX_RISCV_CURRENT_H

#include <asm/percpu.h>
#include <linux/cache.h>
struct task_struct;

/* Shared per-CPU state, distinct from the user image saved in each task. */
struct tls_pcpu {
	/* Assembly and percpu.h use this first word before C type information. */
	unsigned long cpu_offset;
	/* Scheduler ownership and the two protected halves of the task stack. */
	struct task_struct *current_task;
	unsigned long stack_top;
	unsigned long uintr_stack_top;

	/* Native C ABI and trusted entry storage used by host callbacks. */
	unsigned long host_fsbase;
	unsigned long host_gp;
	unsigned long entry_stack;

	/* Scheduling/accounting stays attached to the Flux CPU. */
	int preempt_count;
	int cpu_number;
	int current_proc_key;
	int host_tid;

	/* Entry phase and nesting prevent treating host callbacks as app faults. */
	bool in_kernel;
	unsigned int env_syscall_depth;
	unsigned int host_signal_depth;
};

DECLARE_PER_CPU_ALIGNED(struct tls_pcpu, tls_pcpu);
/* s11 belongs to the CPU, not to the task or either native/application TLS. */
static inline struct tls_pcpu *flux_current_pcpu(void)
{
	register struct tls_pcpu *pcpu asm("s11");

	/* A scheduled continuation may resume with another CPU's s11. */
	asm volatile("" : "=r"(pcpu) : : "memory");
	return pcpu;
}

#define current (flux_current_pcpu()->current_task)
#define get_current() current
#define current_proc_key() (flux_current_pcpu()->current_proc_key)
#endif
