/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Application world entry and exit.
 *
 * While a host thread runs the application, this CPU uses the switcher's IDT
 * and SYSCALL entry and the application page table. Every event the
 * application raises lands here first: the registers go straight into the
 * thread state page, then the host IDT, SYSCALL entry and CR3 are restored and
 * gflux_switcher_enter() returns to the run loop on the host kernel stack.
 * NMI, #DF and #MC keep the host gates. An exception taken in ring 0 while the
 * switcher IDT is loaded is forwarded unchanged to the host handler.
 */
#include <linux/linkage.h>
#include <asm/percpu.h>
#include <asm/segment.h>
#include <asm/msr-index.h>
#include <asm/nospec-branch.h>
#include <asm/ibt.h>
#include <asm/smap.h>
#include "switcher.h"

#define SW(field) PER_CPU_VAR(gflux_switcher_cpu + field)

/* Push the user registers below ax, matching struct gflux_user_frame. */
.macro PUSH_USER_REST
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

.macro SWITCHER_STUB vector
	.p2align 6
	ENDBR
	has_error = (\vector == 8) | (\vector == 10) | (\vector == 11) | \
		    (\vector == 12) | (\vector == 13) | (\vector == 14) | \
		    (\vector == 17) | (\vector == 21) | (\vector == 29) | \
		    (\vector == 30)
	.if has_error
	testb $3, 16(%rsp)
	.else
	testb $3, 8(%rsp)
	.endif
	jz 1f
	.if has_error == 0
	pushq $0
	.endif
	pushq $\vector
	jmp gflux_switcher_trap
1:
	pushq gflux_switcher_host_vectors + 8 * \vector(%rip)
	RET
.endm

	.text

/* void gflux_switcher_enter(void): interrupts disabled, per-CPU state prepared. */
SYM_FUNC_START(gflux_switcher_enter)
	pushq %rbp
	pushq %rbx
	pushq %r12
	pushq %r13
	pushq %r14
	pushq %r15
	movq %rsp, SW(SW_HOST_RSP)

	/* Interrupts stay disabled until IRETQ, so the order of these is free. */
	sidt SW(SW_HOST_IDT)
	movl $MSR_LSTAR, %ecx
	rdmsr
	shlq $32, %rdx
	orq %rdx, %rax
	movq %rax, SW(SW_HOST_LSTAR)
	leaq gflux_switcher_syscall(%rip), %rax
	movq %rax, %rdx
	shrq $32, %rdx
	wrmsr
	lidt SW(SW_USER_IDT)

	movq SW(SW_FRAME_TOP), %rax
	pushq $__USER_DS
	pushq -8(%rax)
	pushq -16(%rax)
	pushq $__USER_CS
	pushq -24(%rax)

	/* The kernel half, this stack and the state page stay mapped. */
	movq SW(SW_USER_CR3), %rbx
	movq %rbx, %cr3

	subq $SW_FRAME_REGS, %rax
	movq 0*8(%rax), %r15
	movq 1*8(%rax), %r14
	movq 2*8(%rax), %r13
	movq 3*8(%rax), %r12
	movq 4*8(%rax), %rbp
	movq 5*8(%rax), %rbx
	movq 6*8(%rax), %r11
	movq 7*8(%rax), %r10
	movq 8*8(%rax), %r9
	movq 9*8(%rax), %r8
	movq 10*8(%rax), %rcx
	movq 11*8(%rax), %rdx
	movq 12*8(%rax), %rsi
	movq 13*8(%rax), %rdi
	movq 14*8(%rax), %rax
	swapgs
	iretq
SYM_FUNC_END(gflux_switcher_enter)

SYM_CODE_START(gflux_switcher_syscall)
	UNWIND_HINT_ENTRY
	ENDBR
	swapgs
	movq %rsp, SW(SW_SCRATCH)
	movq SW(SW_FRAME_TOP), %rsp
	pushq SW(SW_SCRATCH)		/* sp */
	pushq %r11			/* flags */
	pushq %rcx			/* ip */
	pushq $0			/* irq_vector */
	pushq %rax			/* orig_ax */
	pushq %rax			/* ax */
	PUSH_USER_REST
	movq $SW_EXIT_SYSCALL, SW(SW_EXIT)
	jmp gflux_switcher_exit
SYM_CODE_END(gflux_switcher_syscall)

/* Stack: vector, error code, then the hardware frame from ring 3. */
SYM_CODE_START_LOCAL(gflux_switcher_trap)
	UNWIND_HINT_UNDEFINED
	swapgs
	/* SYSCALL clears these through MSR_SYSCALL_MASK; a trap keeps them. */
	cld
	ASM_CLAC
	movq %rax, SW(SW_SCRATCH)
	movq %rsp, %rax
	movq SW(SW_FRAME_TOP), %rsp
	pushq 5*8(%rax)			/* sp */
	pushq 4*8(%rax)			/* flags */
	pushq 2*8(%rax)			/* ip */
	pushq $0			/* irq_vector */
	pushq $-1			/* orig_ax */
	pushq SW(SW_SCRATCH)		/* ax */
	PUSH_USER_REST
	movq 0*8(%rax), %rbx
	movq %rbx, SW(SW_VECTOR)
	movq 1*8(%rax), %rbx
	movq %rbx, SW(SW_ERROR)
	movq %cr2, %rbx
	movq %rbx, SW(SW_ADDRESS)
	movq $SW_EXIT_EXCEPTION, SW(SW_EXIT)
	jmp gflux_switcher_exit
SYM_CODE_END(gflux_switcher_trap)

/* Restore the host world and return from gflux_switcher_enter(). */
SYM_CODE_START_LOCAL(gflux_switcher_exit)
	UNWIND_HINT_UNDEFINED
	movq SW(SW_HOST_CR3), %rax
	movq %rax, %cr3
	lidt SW(SW_HOST_IDT)
	movl $MSR_LSTAR, %ecx
	movq SW(SW_HOST_LSTAR), %rax
	movq %rax, %rdx
	shrq $32, %rdx
	wrmsr
	movq SW(SW_HOST_RSP), %rsp
	popq %r15
	popq %r14
	popq %r13
	popq %r12
	popq %rbx
	popq %rbp
	RET
SYM_CODE_END(gflux_switcher_exit)

/*
 * Deliver an interrupt that arrived in the application world to its host
 * handler, as KVM does after a VM exit: build a kernel-mode IRET frame and
 * call the IDT entry with interrupts still disabled.
 */
SYM_FUNC_START(gflux_switcher_host_interrupt)
	pushq %rbp
	movq %rsp, %rbp
	andq $-16, %rsp
	pushq $__KERNEL_DS
	pushq %rbp
	pushfq
	pushq $__KERNEL_CS
	CALL_NOSPEC rdi
	leave
	RET
SYM_FUNC_END(gflux_switcher_host_interrupt)

	.p2align 6
SYM_CODE_START(gflux_switcher_stubs)
	UNWIND_HINT_UNDEFINED
	vector = 0
	.rept 256
	SWITCHER_STUB vector
	vector = vector + 1
	.endr
SYM_CODE_END(gflux_switcher_stubs)
