/* SPDX-License-Identifier: GPL-2.0 */
/* Nonoverlapping copy candidates; only the diagnostic calls SIMD routines. */
#include <linux/linkage.h>
.text
SYM_FUNC_START(gflux_copy_scalar)
	movq %rdi, %rax
1:
	cmpq $32, %rdx
	jb 5f
	movq 0(%rsi), %r8
	movq 8(%rsi), %r9
	movq 16(%rsi), %r10
	movq 24(%rsi), %r11
	movq %r8, 0(%rdi)
	movq %r9, 8(%rdi)
	movq %r10, 16(%rdi)
	movq %r11, 24(%rdi)
	addq $32, %rsi
	addq $32, %rdi
	subq $32, %rdx
	jmp 1b
5:
	cmpq $8, %rdx
	jb 2f
	movq (%rsi), %r8
	movq %r8, (%rdi)
	addq $8, %rsi
	addq $8, %rdi
	subq $8, %rdx
	jmp 5b
2:
	testq %rdx, %rdx
	jz 4f
3:
	movb (%rsi), %r8b
	movb %r8b, (%rdi)
	incq %rsi
	incq %rdi
	decq %rdx
	jnz 3b
4:
	ret
SYM_FUNC_END(gflux_copy_scalar)

SYM_FUNC_START(gflux_copy_sse)
	movq %rdi, %rax
1:
	cmpq $64, %rdx
	jb 3f
	movdqu 0(%rsi), %xmm0
	movdqu 16(%rsi), %xmm1
	movdqu 32(%rsi), %xmm2
	movdqu 48(%rsi), %xmm3
	movdqu %xmm0, 0(%rdi)
	movdqu %xmm1, 16(%rdi)
	movdqu %xmm2, 32(%rdi)
	movdqu %xmm3, 48(%rdi)
	addq $64, %rsi
	addq $64, %rdi
	subq $64, %rdx
	jmp 1b
3:
	cmpq $16, %rdx
	jb 2f
	movdqu (%rsi), %xmm0
	movdqu %xmm0, (%rdi)
	addq $16, %rsi
	addq $16, %rdi
	subq $16, %rdx
	jmp 3b
2:
	movq %rdx, %rcx
	rep movsb
	ret
SYM_FUNC_END(gflux_copy_sse)

SYM_FUNC_START(gflux_copy_avx)
	movq %rdi, %rax
1:
	cmpq $128, %rdx
	jb 3f
	vmovdqu 0(%rsi), %ymm0
	vmovdqu 32(%rsi), %ymm1
	vmovdqu 64(%rsi), %ymm2
	vmovdqu 96(%rsi), %ymm3
	vmovdqu %ymm0, 0(%rdi)
	vmovdqu %ymm1, 32(%rdi)
	vmovdqu %ymm2, 64(%rdi)
	vmovdqu %ymm3, 96(%rdi)
	addq $128, %rsi
	addq $128, %rdi
	subq $128, %rdx
	jmp 1b
3:
	cmpq $32, %rdx
	jb 2f
	vmovdqu (%rsi), %ymm0
	vmovdqu %ymm0, (%rdi)
	addq $32, %rsi
	addq $32, %rdi
	subq $32, %rdx
	jmp 3b
2:
	movq %rdx, %rcx
	rep movsb
	vzeroupper
	ret
SYM_FUNC_END(gflux_copy_avx)
.section .note.GNU-stack,"",@progbits
