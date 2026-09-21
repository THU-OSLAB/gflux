/* SPDX-License-Identifier: GPL-2.0 */
/* gFlux-only entry layered beside gFlux kernel/x86/entry.S. */

.ifdef GFLUX_R0_TEST
.section .user_text, "ax"
.else
.section .text, "ax"
.endif
.code64

.set GFLUX_NOTIFY_RETURN_VECTOR, 0xf2
.set GFLUX_ORIG_AX_NONE,         -1
.set GFLUX_ORIG_AX_BYTES,        8
.set GFLUX_STACK_ALIGNMENT,      16

.macro GFLUX_PUSH_ALL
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

.macro GFLUX_POP_ALL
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

/*
 * r0 enters with RSP at UIRRV. Reserve orig_ax and save GPRs in the exact
 * order used by gFlux pt_regs, then dispatch without a normal return path.
 */
.global gflux_notification_entry
.type gflux_notification_entry, @function
gflux_notification_entry:
	subq $GFLUX_ORIG_AX_BYTES, %rsp
	movq $GFLUX_ORIG_AX_NONE, (%rsp)
	GFLUX_PUSH_ALL
	movq %rsp, %rdi
	andq $-GFLUX_STACK_ALIGNMENT, %rsp
	call gflux_notification_dispatch
	ud2
.size gflux_notification_entry, . - gflux_notification_entry

/*
 * Restore the interrupted GPR image, leave RSP pointing at UIRRV, and ask r0
 * to restore its protected hardware-return frame. This replaces UIRET.
 */
.global gflux_return_from_notification
.type gflux_return_from_notification, @function
gflux_return_from_notification:
	movq %rdi, %rsp
	GFLUX_POP_ALL
	addq $GFLUX_ORIG_AX_BYTES, %rsp
	int $GFLUX_NOTIFY_RETURN_VECTOR
	ud2
.size gflux_return_from_notification, . - gflux_return_from_notification

.section .note.GNU-stack,"",@progbits
