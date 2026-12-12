/* SPDX-License-Identifier: GPL-2.0 */
#include <asm/page_64_types.h>
#include "pks.h"

/* WRMSR clobbers AX, CX and DX. The caller owns their saved values. */
.macro SET_PKRS mask
	movl	$GFLUX_PKRS_MSR, %ecx
	movl	$\mask, %eax
	xorl	%edx, %edx
	wrmsr
.endm

/* Transfer the frame before changing the scratch mapping. The Linux
 * TSS alias and entry stack are both key zero, accessible only now.
 */
.macro ENTER_TRAP frame, words
	SET_PKRS 0
	cld
	movq	\frame, %rsi
	movq	PER_CPU_VAR(cpu_tss_rw + TSS_sp0), %rdi
	subq	$(8 * \words), %rdi
	movq	%rdi, \frame
	movl	$\words, %ecx
	rep movsq
	ENTER_HOST %rax, %rdi
.endm

/* The active TSS routes hardware frames to private scratch. Save the
 * interrupted rights, including zero in a transition window. Build the
 * Linux continuation on its own IST, with no dependency on GS.
 */
.macro SWITCHER_IST vector, gate
	jmp	.List_\@
	.pushsection .text.gflux_entry, "ax"
.List_\@:
	UNWIND_HINT_UNDEFINED
	pushq	%rax
	pushq	%rcx
	pushq	%rdx
	movl	$GFLUX_PKRS_MSR, %ecx
	rdmsr
	pushq	%rax
	xorl	%eax, %eax
	wrmsr
	movl	$__CPUNODE_SEG, %eax
	lsll	%eax, %eax
	andl	$VDSO_CPUNODE_MASK, %eax
	movq	gflux_host_tss(,%rax,8), %rcx
	movq	gflux_ist_cr3(,%rax,8), %rax
	movq	%rsp, %rdx
	.if \vector == X86_TRAP_DF
	movq	PKS_TSS_IST + 8*IST_INDEX_DF(%rcx), %rsp
	/* #DF does not return. Preserve the error code and hardware frame. */
	pushq	72(%rdx)
	pushq	64(%rdx)
	pushq	56(%rdx)
	pushq	48(%rdx)
	pushq	40(%rdx)
	pushq	32(%rdx)
	.else
	.if \vector == X86_TRAP_NMI
	movq	PKS_TSS_IST + 8*IST_INDEX_NMI(%rcx), %rsp
	.elseif \vector == X86_TRAP_DB
	movq	PKS_TSS_IST + 8*IST_INDEX_DB(%rcx), %rsp
	.else
	movq	PKS_TSS_IST + 8*IST_INDEX_MCE(%rcx), %rsp
	.endif
	pushq	%rdx
	movq	%cr3, %rcx
	pushq	%rcx
	movq	%rsp, %rcx
	pushq	$__KERNEL_DS
	pushq	%rcx
	pushq	$X86_EFLAGS_FIXED
	pushq	$__KERNEL_CS
	pushq	$gflux_ring2_ist_return
	.endif
	pushq	24(%rdx)
	movq	16(%rdx), %rcx
	movq	8(%rdx), %rdx
	movq	%rax, %cr3
	popq	%rax
	jmp	\gate
	.popsection
.endm

.macro RESTORE_IST
	popq	%rsp
	movq	%rax, %cr3
	popq	%rax
	movl	$GFLUX_PKRS_MSR, %ecx
	xorl	%edx, %edx
	wrmsr
	popq	%rdx
	popq	%rcx
.endm

.macro ENTER_CALL
	/* Save the syscall arguments on the private scratch page. The
	 * host root maps a different page at the same address.
	 */
	movq	SW(SW_SELF), %rsp
	addq	$SW_IRET_END, %rsp
	pushq	%rax
	pushq	%rcx
	pushq	%rdx
	SET_PKRS 0
	popq	%rdx
	popq	%rcx
	popq	%rax
	SAVE_CALL
	ENTER_HOST %r11, %rsp
.endm

.macro LEAVE_ROOT
	movq	%rcx, %rdi
	SET_PKRS 0
	movq	%rdi, %rcx
	movq	SW(SW_SCRATCH), %rsp
	ENTER_HOST %r11, %rax
.endm

.macro RESUME_TRAP
	LOAD_GUEST_CR3
	COPY_TRAP
	SET_PKRS GFLUX_PKRS_GUEST
.endm

/* Register-only, nonblocking service on the running application root.
 * Keep the return IP and flags in registers until the Linux task stack
 * is accessible. No Linux return address goes on writable guest memory.
 */
.macro PKS_SERVICE_ENTRY
SYM_CODE_START_LOCAL(gflux_pks_revoke_entry)
	UNWIND_HINT_UNDEFINED
	movq	%rcx, %r9
	movq	%rdx, %r8
	SET_PKRS 0
	movq	PER_CPU_VAR(pcpu_hot + X86_top_of_stack), %rsp
	UNWIND_HINT_END_OF_STACK
	subq	$PTREGS_SIZE, %rsp
	pushq	%r9
	pushq	%r11
	pushq	%rbp
	ENCODE_FRAME_POINTER 24
	SWITCHER_MITIGATION_ENTER
	movq	%r8, %rdx
	movq	%r10, %rcx
	call	gflux_pks_revoke
	movq	%rax, %r9
	SWITCHER_MITIGATION_EXIT
	popq	%rbp
	popq	%r11
	popq	%r8
	SET_PKRS GFLUX_PKRS_GUEST
	movq	%r9, %rax
	movq	%r8, %rcx
	movq	SW(SW_SCRATCH), %rdx
	xorl	%edi, %edi
	xorl	%esi, %esi
	xorl	%r8d, %r8d
	xorl	%r10d, %r10d
	jmp	.Lreturn_cpl2
SYM_CODE_END(gflux_pks_revoke_entry)
.endm
