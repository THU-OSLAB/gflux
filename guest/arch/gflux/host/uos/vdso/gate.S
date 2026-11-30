/* SPDX-License-Identifier: GPL-2.0 */
/* vDSO fallbacks: the application enters the guest with SYSCALL. */

#include <asm/unistd.h>

	.text

	.globl __gflux_vdso_syscall2
	.hidden __gflux_vdso_syscall2
	.type __gflux_vdso_syscall2, @function
__gflux_vdso_syscall2:
	endbr64
	movq %rdi, %rax
	movq %rsi, %rdi
	movq %rdx, %rsi
	syscall
	ret
	.size __gflux_vdso_syscall2, .-__gflux_vdso_syscall2

	.globl __vdso_getcpu
	.type __vdso_getcpu, @function
__vdso_getcpu:
	endbr64
	movl $__NR_getcpu, %eax
	syscall
	ret
	.size __vdso_getcpu, .-__vdso_getcpu
	.weak getcpu
	.set getcpu, __vdso_getcpu

	.section .note.GNU-stack,"",@progbits
