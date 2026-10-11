/* SPDX-License-Identifier: GPL-2.0 */
#include <linux/linkage.h>

#if !defined(CONFIG_KASAN) && !defined(CONFIG_KMSAN)
.section .noinstr.text, "ax"

/* Aligned words stay within a mapped page, including the terminating word. */
SYM_FUNC_START(strlen)
	xorl %eax, %eax
	cmpb $0, (%rdi)
	je .Lstrlen_return

	movq %rdi, %rax
	andq $-8, %rax
	movq (%rax), %rdx
	movl %edi, %ecx
	andl $7, %ecx
	shll $3, %ecx
	movq $-1, %r10
	shlq %cl, %r10
	notq %r10
	orq %r10, %rdx
	movabsq $0x0101010101010101, %r8
	movabsq $0x8080808080808080, %r9

.Lstrlen_word:
	movq %rdx, %rcx
	subq %r8, %rcx
	notq %rdx
	andq %rdx, %rcx
	andq %r9, %rcx
	jnz .Lstrlen_found
	addq $8, %rax
	movq (%rax), %rdx
	jmp .Lstrlen_word

.Lstrlen_found:
	bsfq %rcx, %rdx
	shrq $3, %rdx
	addq %rdx, %rax
	subq %rdi, %rax
.Lstrlen_return:
	RET
SYM_FUNC_END(strlen)
EXPORT_SYMBOL(strlen)
#endif
