/* SPDX-License-Identifier: GPL-2.0 */
/* Shared guest entry/exit points between the guest kernel and its application. */

#include <linux/linkage.h>
#include <asm/asm-offsets.h>
#include <asm/percpu.h>
#include <asm/page.h>
#include <gflux/linux/switcher.h>

/* Save callee-saved registers */
.macro PUSH_CALLEE
	pushq %rbp
	pushq %rbx
	pushq %r12
	pushq %r13
	pushq %r14
	pushq %r15
.endm

/* Restore callee-saved registers */
.macro POP_CALLEE
	popq %r15
	popq %r14
	popq %r13
	popq %r12
	popq %rbx
	popq %rbp
.endm

/*
 * %rdi: prev task
 * %rsi: next task
 */
.pushsection .text, "ax"
SYM_FUNC_START(__switch_to_asm)
	/* This must match the order in inactive_task_frame */
	PUSH_CALLEE
	movq %rsp, TASK_thread_sp(%rdi)
	movq TASK_thread_sp(%rsi), %rsp
	POP_CALLEE
	jmp	__switch_to
SYM_FUNC_END(__switch_to_asm)
.popsection

/*
 * A newly forked process directly context switches into this address.
 *
 * rax: prev task we switched from
 * rbx: kernel thread func (NULL for user thread)
 * r12: kernel thread arg
 */
.pushsection .text, "ax"
SYM_CODE_START(ret_from_fork_asm)
	movq %rax, %rdi		/* prev */
	movq %rsp, %rsi		/* regs */
	movq %rbx, %rdx		/* fn */
	movq %r12, %rcx		/* fn_arg */
	andq $-16, %rsp
	call ret_from_fork
SYM_CODE_END(ret_from_fork_asm)
.popsection

.pushsection .text, "ax"
/*
 * Enter the application of the current task. %rdi: this CPU's thread state
 * page, with frame and kernel_sp set. The guest kernel TLS bases are the
 * current ones. Returns only if the host thread runs no guest process.
 */
SYM_CODE_START(gflux_run_user)
	rdfsbase %rax
	movq %rax, ST_kernel_fsbase(%rdi)
	rdgsbase %rax
	movq %rax, ST_kernel_gsbase(%rdi)
	movl $GFLUX_HYPERCALL_RUN, %eax
	syscall
	ud2
SYM_CODE_END(gflux_run_user)

/*
 * The switcher resumes here when the application stops, with RSP at
 * kernel_sp: the pt_regs slot at the top of the current task's stack.
 * gflux_user_exit() returns the state page to resume the application with.
 * Calls on this path are all matched by returns, so the application's own
 * RET after its SYSCALL still finds its return address on top of the
 * return stack buffer.
 */
SYM_CODE_START(gflux_kernel_entry)
	movq %rsp, %rdi
	andq $-16, %rsp
	call gflux_user_exit
	movq %rax, %rdi
	jmp gflux_run_user
SYM_CODE_END(gflux_kernel_entry)
.popsection
