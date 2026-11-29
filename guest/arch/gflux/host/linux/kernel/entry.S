/* SPDX-License-Identifier: GPL-2.0 */

#include <linux/linkage.h>
#include <asm/asm-offsets.h>
#include <asm/percpu.h>
#include <asm/page.h>
#include <asm/thread_info.h>
#include <asm/irq.h>
#include <asm/processor-flags.h>
#include <uapi/asm/unistd_64.h>
#include <uapi/asm-generic/errno-base.h>
#include <gflux/linux/layout.h>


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

/* Save all registers except RSP */
.macro PUSH_ALL
	pushq %rax
	pushq %rdi
	pushq %rsi
	pushq %rdx
	pushq %rcx
	pushq %r8
	pushq %r9
	pushq %r10
	pushq %r11
	pushq %rbx
	pushq %rbp
	pushq %r12
	pushq %r13
	pushq %r14
	pushq %r15
.endm

/* Restore all registers except RSP */
.macro POP_ALL
	popq %r15
	popq %r14
	popq %r13
	popq %r12
	popq %rbp
	popq %rbx
	popq %r11
	popq %r10
	popq %r9
	popq %r8
	popq %rcx
	popq %rdx
	popq %rsi
	popq %rdi
	popq %rax
.endm

/* No return, just halt the CPU. */
.macro NORET
	hlt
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
 * Run the application whose registers syscall_ret_to_user() stored in the
 * thread state page. RUN returns when the application needs the guest; then
 * rebuild pt_regs at the top of the current task's stack and handle the exit.
 * EINTR means a host signal was handled first; the application has not run.
 */
SYM_CODE_START(gflux_run_user)
1:	movl $__NR_ioctl, %eax
	movslq gflux_host_dev_fd(%rip), %rdi
	movl $GFLUX_IOCTL_RUN, %esi
	xorl %edx, %edx
	syscall
	cmpq $-EINTR, %rax
	je 1b
	testq %rax, %rax
	jnz 2f
	movq %gs:tls_pcpu+PCPU_stack_top(%rip), %rsp
	subq $REGS_SIZE, %rsp
	movq %rsp, %rdi
	call gflux_user_exit
2:	ud2
SYM_CODE_END(gflux_run_user)

/* The host process called gflux_syscall_env(); return to its caller. */
SYM_CODE_START(syscall_ret_to_env)
	movq %rdi, %rsp
	POP_ALL
	movq 0x10(%rsp), %r11 /* saved user ip */
	movq 0x20(%rsp), %rsp /* saved user sp, already past call return addr */
	subq $0x8, %rsp
	movq %r11, (%rsp)
	ret
SYM_CODE_END(syscall_ret_to_env)
.popsection

.macro SYSCALL_PUSH_REGS
	pushq %rsp
	pushfq /* save rflags */
	subq $0x18, %rsp /* skip ip, irq_vector and orig_ax */
	PUSH_ALL
.endm

/*
 * Entry point for gflux Env syscalls, already
 * running on a kernel stack.
 *
 * rdi: syscall number
 * rsi, rdx, rcx, r8, r9, 0x8(rsp): args 1~6
 */
.pushsection .text, "ax"
SYM_FUNC_START(gflux_syscall_env)
	movq %rdi, %rax /* save again for syscall_get_nr */
	SYSCALL_PUSH_REGS
	movq %rdi, %rsi
	movq %rsp, %rdi
	andq $-16, %rsp
	call syscall_entry_env
	NORET
SYM_FUNC_END(gflux_syscall_env)
.popsection

