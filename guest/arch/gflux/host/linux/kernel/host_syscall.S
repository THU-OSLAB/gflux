/* SPDX-License-Identifier: GPL-2.0 */
#include <linux/linkage.h>
#include <asm/unistd.h>
#include <linux/errno.h>
#include <gflux/linux/switcher.h>
#include <gflux/linux/detach.h>

.text
SYM_FUNC_START(gflux_bind_aspace)
#ifdef CONFIG_GFLUX_DETACH
	/* Bootstrap stays on the control mm through exec. A kernel thread
	 * can borrow the last active execution mm until the next RUN.
	 */
	movl %cs, %eax
	testb $1, %al
	jnz 1f
	testl %edx, %edx
	jz 1f
	movl $__NR_ioctl, %eax
	int $GFLUX_DETACH_GATE
	ret
1:	xorl %eax, %eax
#else
#ifdef CONFIG_RING2
	/* Before the first RUN, CPL3 still uses the Linux ioctl. */
	movl %cs, %eax
	testb $1, %al
	movl $__NR_ioctl, %eax
	jnz 1f
#endif
	movl $GFLUX_HYPERCALL_BIND, %eax
1:	syscall
#endif
	ret
SYM_FUNC_END(gflux_bind_aspace)

#ifdef CONFIG_RING2
/* A vCPU may still be on the host mm before its first RUN. */
SYM_FUNC_START(gflux_revoke_local)
	movl %cs, %eax
	testb $1, %al
	jnz 1f
	movq %rcx, %r10
	movl $GFLUX_HYPERCALL_REVOKE, %eax
	syscall
	ret
1:	movq $-EAGAIN, %rax
	ret
SYM_FUNC_END(gflux_revoke_local)
#endif

SYM_FUNC_START(host_syscall)
	movq %rdi, %rax
	movq %rsi, %rdi
	movq %rdx, %rsi
	movq %rcx, %rdx
	movq %r8,  %r10
	movq %r9,  %r8
	movq 0x8(%rsp), %r9
#ifdef CONFIG_GFLUX_DETACH
	movl %cs, %ecx
	testb $1, %cl
	jnz 1f
	int $GFLUX_DETACH_GATE
	ret
1:
#endif
	syscall
	ret
SYM_FUNC_END(host_syscall)
.section .note.GNU-stack,"",@progbits
