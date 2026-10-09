/* SPDX-License-Identifier: GPL-2.0 */
#define __ASSEMBLY__
#define PAGE_SIZE 4096
#define REGS_SIZE 160
#include <asm/irq_stack.h>
.text
.globl irq_stack_ceiling
.type irq_stack_ceiling, @function
irq_stack_ceiling:
#ifdef CONFIG_GFLUX_MPK
	GFLUX_IRQ_STACK_CEILING %rsi, %rax, %rdi, %edx
#else
	GFLUX_IRQ_STACK_CEILING %rsi, %rax, %rdi
#endif
	ret
.size irq_stack_ceiling, .-irq_stack_ceiling
.section .note.GNU-stack,"",@progbits
