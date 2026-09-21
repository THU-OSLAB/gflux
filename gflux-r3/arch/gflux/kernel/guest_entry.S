/* SPDX-License-Identifier: GPL-2.0 */
#include <linux/linkage.h>
#include <asm/thread_info.h>

.section .text, "ax"
SYM_CODE_START(gflux_guest_entry)
	cld
#ifdef CONFIG_SMP
	movq $__per_cpu_load, %rax
	movq %rax, __per_cpu_offset(%rip)
#else
	xorl %eax, %eax
#endif
	wrgsbase %rax
	leaq init_stack + THREAD_SIZE - PAGE_SIZE(%rip), %rsp
	xorq %rbp, %rbp
	call gflux_guest_start
	ud2
SYM_CODE_END(gflux_guest_entry)
.section .note.GNU-stack,"",@progbits
