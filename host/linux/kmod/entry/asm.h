/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Register and return conventions for x86-64 entry code. Include this after
 * the asm headers (percpu, segment, processor-flags, nospec-branch); it only
 * defines macros.
 */
#ifndef _GFLUX_ENTRY_ASM_H
#define _GFLUX_ENTRY_ASM_H

/* The application may set these flags; IF is always set, TF, IOPL and VM never. */
#define USER_FLAGS (X86_EFLAGS_CF | X86_EFLAGS_PF | X86_EFLAGS_AF | \
		    X86_EFLAGS_ZF | X86_EFLAGS_SF | X86_EFLAGS_DF | \
		    X86_EFLAGS_OF | X86_EFLAGS_RF | X86_EFLAGS_AC | X86_EFLAGS_ID)

/* The error-code vectors, matching the host's IDT entries. */
#define SW_HAS_ERROR(vector) ((vector == 8) | (vector == 10) | (vector == 11) | \
			      (vector == 12) | (vector == 13) | (vector == 14) | \
			      (vector == 17) | (vector == 21) | (vector == 29) | \
			      (vector == 30))

/*
 * The external module headers do not ship arch/x86/entry/calling.h, so the
 * user entry macros used below live here verbatim from the 6.8 source. The
 * module loader applies their alternatives to module text, as it does for the
 * nospec-branch.h macros.
 */
#ifdef CONFIG_CPU_IBRS_ENTRY
.macro IBRS_ENTER
	ALTERNATIVE "jmp .Lend_\@", "", X86_FEATURE_KERNEL_IBRS
	movl $MSR_IA32_SPEC_CTRL, %ecx
	movq PER_CPU_VAR(x86_spec_ctrl_current), %rdx
	movl %edx, %eax
	shr $32, %rdx
	wrmsr
.Lend_\@:
.endm

.macro IBRS_EXIT
	ALTERNATIVE "jmp .Lend_\@", "", X86_FEATURE_KERNEL_IBRS
	movl $MSR_IA32_SPEC_CTRL, %ecx
	movq PER_CPU_VAR(x86_spec_ctrl_current), %rdx
	movl %edx, %eax
	andl $(~SPEC_CTRL_IBRS), %eax
	shr $32, %rdx
	wrmsr
.Lend_\@:
.endm
#else
.macro IBRS_ENTER
.endm
.macro IBRS_EXIT
.endm
#endif

/*
 * Mitigate Spectre v1 for the conditional swapgs paths: a user entry may
 * speculatively skip the swapgs and a kernel entry may speculatively perform
 * one.
 */
.macro FENCE_SWAPGS_USER_ENTRY
	ALTERNATIVE "", "lfence", X86_FEATURE_FENCE_SWAPGS_USER
.endm

/* The same entry and exit work entry_SYSCALL_64 does around its handler. */
.macro SWITCHER_MITIGATION_ENTER
	IBRS_ENTER
	UNTRAIN_RET
	CLEAR_BRANCH_HISTORY
.endm

.macro SWITCHER_MITIGATION_EXIT
	IBRS_EXIT
	CLEAR_CPU_BUFFERS
.endm

/*
 * Sign-extend an address from the CPU's virtual address width, %cl = 64 minus
 * that width: WRGSBASE and SYSRET fault in ring 0 otherwise.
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

/*
 * Swap to the user GS and replace the application's base with the guest
 * kernel's. No per-CPU access may follow. NMI and #MC entries load the kernel
 * GS base themselves (FSGSBASE).
 */
.macro SWITCHER_GS_TO_GUEST
	swapgs
	rdgsbase %rax
	movq %rax, ST_GSBASE(%rbx)
	movq ST_KERNEL_GSBASE(%rbx), %rax
	CANONICAL %rax
	wrgsbase %rax
.endm

/* Validated IP/SP in R8/R9, masked flags in AX, state in BX. */
.macro SYSRET_APP iret
	/*
	 * SYSRET is cheaper than IRET when it restores the same state: RCX and
	 * R11 hold RIP and RFLAGS, as after the application's own SYSCALL.
	 */
	cmpq ST_CX(%rbx), %r8
	jne \iret
	cmpq ST_R11(%rbx), %rax
	jne \iret
	testq $X86_EFLAGS_RF, %rax
	jnz \iret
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
	movq 9*8(%rax), %r8
	movq 11*8(%rax), %rdx
	movq 12*8(%rax), %rsi
	movq 13*8(%rax), %rdi
	movq %r9, %rsp
	movq 8*8(%rax), %r9
	movq 14*8(%rax), %rax
	sysretq
.endm

/* CPL3 IRET with the user GS installed. RSP must point to writable
 * hardware frame storage. R8/R9 and AX hold the checked IP, SP and flags.
 */
.macro IRET_APP
	pushq $__USER_DS
	pushq %r9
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
	iretq
.endm

#endif /* _GFLUX_ENTRY_ASM_H */
