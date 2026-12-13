/* SPDX-License-Identifier: GPL-2.0 */
/* The isolated root shares its hardware entry stacks with Linux.
 * The task stack and vCPU are accessible only after ENTER_HOST.
 */

.macro SWITCHER_IST vector, gate
	/* IST can interrupt either side of SWAPGS. Recover the host root
	 * through the kernel's CPUNODE descriptor without touching GS.
	 */
	pushq %rax
	movq %cr3, %rax
	pushq %rax
	movl $__CPUNODE_SEG, %eax
	lsll %eax, %eax
	andl $VDSO_CPUNODE_MASK, %eax
	movq gflux_ist_cr3(,%rax,8), %rax
	movq %rax, %cr3
	.if \vector == X86_TRAP_DF
	addq $8, %rsp
	popq %rax
	.else
	/* Let Linux's paranoid entry handle GS and return to a ring 0
	 * continuation with the original hardware frame intact.
	 */
	movq %rsp, %rax
	pushq $__KERNEL_DS
	pushq %rax
	pushq $X86_EFLAGS_FIXED
	pushq $__KERNEL_CS
	pushq $gflux_ring2_ist_return
	movq 48(%rsp), %rax
	.endif
	jmp \gate
.endm

.macro RESTORE_IST
	movq	%rax, %cr3
.endm

.macro ENTER_CALL
	movq	%r11, SW(SW_IRET)
	ENTER_HOST %r11, %rsp
	movq	SW(SW_STATE), %r11
	movq	(ENTRY_SAVE_SP + 8)(%r11), %r11
	SAVE_CALL
	movq	SW(SW_ACTIVE), %r11
.endm

.macro LEAVE_ROOT
	ENTER_HOST %r11, %rax
	movq	SW(SW_STATE), %rsp
	movq	ENTRY_SAVE_SP(%rsp), %rsp
.endm

.macro ENTER_TRAP frame, words
	ENTER_HOST %rax, %rdi
.endm

.macro RESUME_TRAP
	COPY_TRAP
	LOAD_GUEST_CR3
.endm
