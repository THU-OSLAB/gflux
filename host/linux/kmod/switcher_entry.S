/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Switch between the guest kernel and its application without leaving
 * either for the host.
 *
 * While a host thread is scheduled, its CPU uses the switcher's SYSCALL entry
 * and IDT. The guest kernel runs in ring 3 of the host process on the host
 * page table; the application runs in ring 3 on its own page table, with
 * in_app set. Then:
 *
 *  - SYSCALL from the guest kernel with RAX = GFLUX_HYPERCALL_RUN enters the
 *    application with the registers in the thread state page; any other
 *    SYSCALL from the guest kernel goes to the host SYSCALL entry unchanged.
 *  - SYSCALL or an exception from the application stores its registers in
 *    the state page and IRETs to the guest kernel exit point.
 *  - An interrupt or machine check in the application does the same, then
 *    enters the host handler as if it had interrupted the guest kernel at
 *    its exit point.
 *  - Exceptions and interrupts in ring 0 or in the guest kernel go to the
 *    host IDT entry unchanged. NMI and #DF keep the host gates; the host NMI
 *    path from ring 3 does no return work.
 *
 * Interrupts stay disabled from entry until the final IRETQ or SYSRETQ.
 */
#include <linux/linkage.h>
#include <linux/errno.h>
#include <asm/asm-offsets.h>
#include <asm/percpu.h>
#include <asm/segment.h>
#include <asm/processor-flags.h>
#include <asm/irq_vectors.h>
#include <asm/trapnr.h>
#include <asm/nospec-branch.h>
#include <asm/ibt.h>
#include <asm/smap.h>
#include <gflux/linux/switcher.h>
#include "switcher.h"

#define SW(field) PER_CPU_VAR(gflux_switcher_cpu + field)

/* The application may set these flags; IF is always set, TF, IOPL and VM never. */
#define USER_FLAGS (X86_EFLAGS_CF | X86_EFLAGS_PF | X86_EFLAGS_AF | \
		    X86_EFLAGS_ZF | X86_EFLAGS_SF | X86_EFLAGS_DF | \
		    X86_EFLAGS_OF | X86_EFLAGS_RF | X86_EFLAGS_AC | X86_EFLAGS_ID)

/*
 * Sign-extend an address from the CPU's virtual address width, %cl = 64 minus
 * that width: WRFSBASE, WRGSBASE and SYSRET fault in ring 0 otherwise.
 */
.macro CANONICAL reg
	shlq %cl, \reg
	sarq %cl, \reg
.endm

/* Host addresses must not reach ring 3: clear what the switcher used. */
.macro CLEAR_SCRATCH
	xorl %eax, %eax
	xorl %ebx, %ebx
	xorl %edx, %edx
	xorl %r12d, %r12d
.endm

/* Push the application registers below ax, matching struct gflux_user_frame. */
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
	has_error = (\vector == 8) | (\vector == 10) | (\vector == 11) | \
		    (\vector == 12) | (\vector == 13) | (\vector == 14) | \
		    (\vector == 17) | (\vector == 21) | (\vector == 29) | \
		    (\vector == 30)
	UNWIND_HINT_IRET_ENTRY offset=8*has_error
	ENDBR
	.if has_error
	testb $3, 16(%rsp)
	.else
	testb $3, 8(%rsp)
	.endif
	jz 2f
	swapgs
	lfence
	testb $1, SW(SW_IN_APP)
	jnz 1f
	swapgs
2:
	pushq gflux_switcher_host_vectors + 8 * \vector(%rip)
	RET
1:
	.if has_error == 0
	pushq $0
	.endif
	pushq $\vector
	jmp gflux_switcher_trap
.endm

	.text

SYM_CODE_START(gflux_switcher_syscall)
	UNWIND_HINT_ENTRY
	ENDBR
	swapgs
	lfence
	testb $1, SW(SW_IN_APP)
	jnz .Lapp_syscall
	cmpq $GFLUX_HYPERCALL_RUN, %rax
	je .Lrun
	swapgs
	ANNOTATE_RETPOLINE_SAFE
	jmp *gflux_host_lstar(%rip)

.Lapp_syscall:
	movq %rsp, SW(SW_SCRATCH)
	movq SW(SW_STATE), %rsp
	addq $ST_FRAME_TOP, %rsp
	pushq SW(SW_SCRATCH)		/* sp */
	pushq %r11			/* flags */
	pushq %rcx			/* ip */
	pushq $0			/* irq_vector */
	pushq %rax			/* orig_ax */
	pushq %rax			/* ax */
	PUSH_USER_REST
	movq SW(SW_STATE), %rbx
	movq $SW_EXIT_SYSCALL, ST_EXIT(%rbx)
	movq SW(SW_SELF), %rsp
	addq $SW_IRET_END, %rsp
	call gflux_switcher_leave_app
	jmp gflux_switcher_to_kernel

.Lrun:
	movq SW(SW_USER_CR3), %rax
	testq %rax, %rax
	jz .Lno_app
	/* The guest kernel resumes at kernel_entry; its registers need not survive. */
	movq SW(SW_STATE), %rbx
	movl ST_PUBLISH_COUNT(%rbx), %edi
	testl %edi, %edi
	jz .Lrun_pending
	/* SYSCALL did not change RSP. The host task's kernel stack is idle. */
	movq PER_CPU_VAR(pcpu_hot + X86_top_of_stack), %rsp
	UNWIND_HINT_END_OF_STACK
	call gflux_switcher_publish
	/* Do not expose the C ABI's scratch registers on a guest exit. */
	xorl %edi, %edi
	xorl %esi, %esi
	xorl %r8d, %r8d
	xorl %r9d, %r9d
	xorl %r10d, %r10d
.Lrun_pending:
	UNWIND_HINT_UNDEFINED
	/* An event posted since the guest last looked stops the application at once. */
	cmpq $0, ST_PENDING(%rbx)
	jne .Lpending
	/* The guest may rewrite the state page meanwhile; read each value once. */
	movzbl gflux_switcher_va_shift(%rip), %ecx
	movq ST_IP(%rbx), %r8
	movq %r8, %rdx
	CANONICAL %rdx
	cmpq %r8, %rdx
	jne .Lbad_ip

	movq ST_FSBASE(%rbx), %rax
	CANONICAL %rax
	wrfsbase %rax
	movq ST_GSBASE(%rbx), %rax
	CANONICAL %rax
	swapgs
	wrgsbase %rax
	swapgs

	movq %cr3, %rax
	orq gflux_switcher_noflush(%rip), %rax
	movq %rax, SW(SW_HOST_CR3)
	movq SW(SW_USER_CR3), %rax
	cmpb $0, SW(SW_FLUSH)
	jne 1f
	orq gflux_switcher_noflush(%rip), %rax
1:	movb $0, SW(SW_FLUSH)
	movq %rax, %cr3
	movb $1, SW(SW_IN_APP)

	/*
	 * SYSRET is cheaper than IRET when it restores the same state: RCX and
	 * R11 hold RIP and RFLAGS, as after the application's own SYSCALL.
	 */
	movq ST_FLAGS(%rbx), %rax
	andq $USER_FLAGS, %rax
	orq $(X86_EFLAGS_IF | X86_EFLAGS_FIXED), %rax
	cmpq ST_CX(%rbx), %r8
	jne .Liret_app
	cmpq ST_R11(%rbx), %rax
	jne .Liret_app
	testq $X86_EFLAGS_RF, %rax
	jnz .Liret_app
	movq %rax, %r11
	movq %r8, %rcx
	movq %rbx, %rax
	movq 0*8(%rax), %r15
	movq 1*8(%rax), %r14
	movq 2*8(%rax), %r13
	movq 3*8(%rax), %r12
	movq 4*8(%rax), %rbp
	movq 5*8(%rax), %rbx
	movq 7*8(%rax), %r10
	movq 8*8(%rax), %r9
	movq 9*8(%rax), %r8
	movq 11*8(%rax), %rdx
	movq 12*8(%rax), %rsi
	movq 13*8(%rax), %rdi
	movq ST_SP(%rax), %rsp
	movq 14*8(%rax), %rax
	swapgs
	sysretq

.Liret_app:
	movq SW(SW_SELF), %rsp
	addq $SW_IRET_END, %rsp
	pushq $__USER_DS
	pushq ST_SP(%rbx)
	pushq %rax
	pushq $__USER_CS
	pushq %r8
	movq %rbx, %rax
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

	/* IRET would fault in ring 0; report what the CPU reports. */
.Lbad_ip:
	movq $SW_EXIT_EXCEPTION, ST_EXIT(%rbx)
	movq $13, ST_VECTOR(%rbx)
	movq $0, ST_ERROR(%rbx)
	movq $0, ST_ADDRESS(%rbx)
	jmp gflux_switcher_to_kernel

.Lpending:
	movq $SW_EXIT_EVENT, ST_EXIT(%rbx)
	jmp gflux_switcher_to_kernel

	/* This host thread has no application page table. */
.Lno_app:
	movq $-ENOEXEC, %rax
	swapgs
	sysretq
SYM_CODE_END(gflux_switcher_syscall)

/* Stack: vector, error code, then the hardware frame from the application. */
SYM_CODE_START_LOCAL(gflux_switcher_trap)
	UNWIND_HINT_UNDEFINED
	/* SYSCALL clears these through MSR_SYSCALL_MASK; a trap keeps them. */
	cld
	ASM_CLAC
	movq %rax, SW(SW_SCRATCH)
	movq %rsp, %rax
	movq SW(SW_STATE), %rsp
	addq $ST_FRAME_TOP, %rsp
	pushq 5*8(%rax)			/* sp */
	pushq 4*8(%rax)			/* flags */
	pushq 2*8(%rax)			/* ip */
	pushq $0			/* irq_vector */
	pushq $-1			/* orig_ax */
	pushq SW(SW_SCRATCH)		/* ax */
	PUSH_USER_REST
	movq SW(SW_STATE), %rbx
	movq %rax, %r12
	movq SW(SW_SELF), %rsp
	addq $SW_IRET_END, %rsp
	call gflux_switcher_leave_app
	movq 0*8(%r12), %rcx
	cmpq $FIRST_EXTERNAL_VECTOR, %rcx
	jae .Linterrupt
	cmpq $X86_TRAP_MC, %rcx
	je .Linterrupt
	movq %rcx, ST_VECTOR(%rbx)
	movq 1*8(%r12), %rax
	movq %rax, ST_ERROR(%rbx)
	movq %cr2, %rax
	movq %rax, ST_ADDRESS(%rbx)
	movq $SW_EXIT_EXCEPTION, ST_EXIT(%rbx)
	jmp gflux_switcher_to_kernel

	/*
	 * Interrupts and machine checks belong to the host. Make the hardware
	 * frame return to the guest kernel exit point and enter the host handler
	 * with it, as if the event had arrived there.
	 */
.Linterrupt:
	movq $SW_EXIT_EVENT, ST_EXIT(%rbx)
	movq ST_KERNEL_ENTRY(%rbx), %rax
	movzbl gflux_switcher_va_shift(%rip), %ecx
	CANONICAL %rax
	movq %rax, 2*8(%r12)
	movq 0*8(%r12), %rcx
	movq $(X86_EFLAGS_IF | X86_EFLAGS_FIXED), 4*8(%r12)
	movq ST_KERNEL_SP(%rbx), %rax
	movq %rax, 5*8(%r12)
	leaq 2*8(%r12), %rsp
	pushq gflux_switcher_host_vectors(, %rcx, 8)
	CLEAR_SCRATCH
	xorl %ecx, %ecx
	swapgs
	RET
SYM_CODE_END(gflux_switcher_trap)

/*
 * Return to the host page table and the guest kernel TLS. In: %rbx = state
 * page, kernel GS, %rsp on the per-CPU IRET area. Clobbers %rax and %rcx.
 */
SYM_FUNC_START_LOCAL(gflux_switcher_leave_app)
	movq SW(SW_HOST_CR3), %rax
	movq %rax, %cr3
	movb $0, SW(SW_IN_APP)
	movzbl gflux_switcher_va_shift(%rip), %ecx
	rdfsbase %rax
	movq %rax, ST_FSBASE(%rbx)
	movq ST_KERNEL_FSBASE(%rbx), %rax
	CANONICAL %rax
	wrfsbase %rax
	swapgs
	rdgsbase %rax
	movq %rax, ST_GSBASE(%rbx)
	movq ST_KERNEL_GSBASE(%rbx), %rax
	CANONICAL %rax
	wrgsbase %rax
	swapgs
	RET
SYM_FUNC_END(gflux_switcher_leave_app)

/*
 * Resume the guest kernel at its exit point. In: %rbx = state page, kernel
 * GS. SYSRET to a non-canonical RIP faults in ring 0, so the entry point is
 * made canonical first.
 */
SYM_CODE_START_LOCAL(gflux_switcher_to_kernel)
	UNWIND_HINT_UNDEFINED
	movq ST_KERNEL_ENTRY(%rbx), %rax
	movzbl gflux_switcher_va_shift(%rip), %ecx
	CANONICAL %rax
	movq %rax, %rcx
	movq $(X86_EFLAGS_IF | X86_EFLAGS_FIXED), %r11
	movq ST_KERNEL_SP(%rbx), %rsp
	CLEAR_SCRATCH
	swapgs
	sysretq
SYM_CODE_END(gflux_switcher_to_kernel)

	.p2align 6
SYM_CODE_START(gflux_switcher_stubs)
	UNWIND_HINT_UNDEFINED
	vector = 0
	.rept 256
	SWITCHER_STUB vector
	vector = vector + 1
	.endr
SYM_CODE_END(gflux_switcher_stubs)
