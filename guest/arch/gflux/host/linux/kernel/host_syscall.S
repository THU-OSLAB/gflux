/* SPDX-License-Identifier: GPL-2.0 */
#include <linux/linkage.h>
#include <asm/unistd.h>
#include <gflux/linux/switcher.h>

.text
SYM_FUNC_START(gflux_bind_aspace)
#ifdef CONFIG_RING2
	/* Before the first RUN, CPL3 still uses the Linux ioctl. */
	movl %cs, %eax
	testb $1, %al
	movl $__NR_ioctl, %eax
	jnz 1f
#endif
	movl $GFLUX_HYPERCALL_BIND, %eax
1:	syscall
	ret
SYM_FUNC_END(gflux_bind_aspace)

SYM_FUNC_START(host_syscall)
	movq %rdi, %rax
	movq %rsi, %rdi
	movq %rdx, %rsi
	movq %rcx, %rdx
	movq %r8,  %r10
	movq %r9,  %r8
	movq 0x8(%rsp), %r9
	syscall
	ret
SYM_FUNC_END(host_syscall)
.section .note.GNU-stack,"",@progbits
