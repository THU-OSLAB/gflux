/* SPDX-License-Identifier: GPL-2.0 */
#include <linux/linkage.h>

.text
/* Linux has consumed the signal frame and restored the interrupted FPU and
 * FSBASE. Switch to the host thread TLS before invoking any guest C code.
 */
SYM_CODE_START(gflux_user_irq_entry)
	rdfsbase %rax
	wrfsbase %rsi
	movq %rax, %rsi
	jmp gflux_resume_user_irq
SYM_CODE_END(gflux_user_irq_entry)
.section .note.GNU-stack,"",@progbits
