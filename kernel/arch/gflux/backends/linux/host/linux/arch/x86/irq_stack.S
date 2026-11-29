/* SPDX-License-Identifier: GPL-2.0 */
#include <linux/linkage.h>

.text
/* Called from the worker signal stack. %rbp is callee-saved on both stacks. */
SYM_FUNC_START(flux_call_posix_kernel_irq)
	pushq %rbp
	movq %rsp, %rbp
	movq %rdx, %rsp
	andq $-16, %rsp
	call flux_handle_posix_kernel_irq
	movq %rbp, %rsp
	popq %rbp
	ret
SYM_FUNC_END(flux_call_posix_kernel_irq)
.section .note.GNU-stack,"",@progbits
