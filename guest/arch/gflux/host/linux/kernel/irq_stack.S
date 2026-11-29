/* SPDX-License-Identifier: GPL-2.0 */
#include <linux/linkage.h>

.text
/* Linux has consumed the signal frame and restored the interrupted FPU and
 * FSBASE. Switch to the worker TLS before invoking any guest C code.
 */
SYM_CODE_START(flux_user_irq_entry)
	rdfsbase %rax
	wrfsbase %rsi
	movq %rax, %rsi
	jmp flux_resume_user_irq
SYM_CODE_END(flux_user_irq_entry)
.section .note.GNU-stack,"",@progbits
