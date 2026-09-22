/* SPDX-License-Identifier: GPL-2.0 */
#include <linux/linkage.h>
#include <asm/thread_info.h>
#include <uapi/asm/gflux_boot.h>

.section .text, "ax"
SYM_CODE_START(gflux_guest_entry)
	cld
	movq %rdi, %rbx /* Boot-info pointer survives the GS service arguments. */
#ifdef CONFIG_SMP
	movq $__per_cpu_load, %rax
	movq %rax, __per_cpu_offset(%rip)
#else
	xorl %eax, %eax
#endif
	movq %rax, %rdi
	movl $GFLUX_SERVICE_SET_GSBASE, %eax
	int $GFLUX_SERVICE_VECTOR
	testq %rax, %rax
	jne .Lguest_gs_rejected
	movq %rbx, %rdi
	leaq init_stack + THREAD_SIZE - PAGE_SIZE(%rip), %rsp
	xorq %rbp, %rbp
	call gflux_guest_start
.Lguest_gs_rejected:
	ud2
SYM_CODE_END(gflux_guest_entry)
.section .note.GNU-stack,"",@progbits
