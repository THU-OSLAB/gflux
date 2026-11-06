/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_FLUX_RISCV_PTRACE_H
#define _ASM_FLUX_RISCV_PTRACE_H

#include <linux/types.h>
#include <uapi/asm/ptrace.h>

/* user_regs_struct is the Linux signal/ptrace prefix, in architectural order. */
struct pt_regs {
	union {
		struct user_regs_struct user;
		struct {
			unsigned long epc;
			unsigned long ra;
			unsigned long sp;
			unsigned long gp;
			unsigned long tp;
			unsigned long t0;
			unsigned long t1;
			unsigned long t2;
			unsigned long s0;
			unsigned long s1;
			unsigned long a0;
			unsigned long a1;
			unsigned long a2;
			unsigned long a3;
			unsigned long a4;
			unsigned long a5;
			unsigned long a6;
			unsigned long a7;
			unsigned long s2;
			unsigned long s3;
			unsigned long s4;
			unsigned long s5;
			unsigned long s6;
			unsigned long s7;
			unsigned long s8;
			unsigned long s9;
			unsigned long s10;
			unsigned long s11;
			unsigned long t3;
			unsigned long t4;
			unsigned long t5;
			unsigned long t6;
		};
	};
	unsigned long orig_a0;
	unsigned long status;
	unsigned long cause;
	unsigned long badaddr;
	unsigned long umode;
	unsigned long reserved;
	struct __riscv_d_ext_state fp;
	int pending_signal;
	int signal_code;
	unsigned long pkru;
	unsigned long pkprev;
	unsigned long entry_phase;
	unsigned long in_kernel;
	unsigned long kind;
} __aligned(16);

#define user_mode(regs) ((regs)->umode)
#define regs_irqs_disabled(regs) (!((regs)->status & 16))
#define instruction_pointer(regs) ((regs)->epc)
#define instruction_pointer_set(regs, value) ((regs)->epc = (value))
#define user_stack_pointer(regs) ((regs)->sp)
#define kernel_stack_pointer(regs) ((regs)->sp)
#define current_user_stack_pointer() (current_pt_regs()->sp)
#define regs_return_value(regs) ((regs)->a0)
#define regs_set_return_value(regs, value) ((regs)->a0 = (value))
#define regs_get_kernel_argument(regs, n) ((&((regs)->a0))[n])
#define MAX_REG_OFFSET offsetof(struct pt_regs, t6)
static inline unsigned long regs_get_register(struct pt_regs *regs,
					      unsigned int offset)
{
	return offset <= MAX_REG_OFFSET ?
		       *(unsigned long *)((char *)regs + offset) :
		       0;
}

struct task_struct;
int ptrace_request(struct task_struct *task, long request, unsigned long addr,
		   unsigned long data);
static inline long arch_ptrace(struct task_struct *task, long request,
			       unsigned long addr, unsigned long data)
{
	return ptrace_request(task, request, addr, data);
}

static inline void ptrace_disable(struct task_struct *task)
{
}
#endif
