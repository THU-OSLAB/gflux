/* SPDX-License-Identifier: GPL-2.0 */
#include <linux/linkage.h>

.text
/* Linux has consumed the signal frame and restored the interrupted FPU and
 * FSBASE. Switch to the worker TLS before invoking any LibOS C code.
 */
SYM_CODE_START(flux_posix_user_entry)
	rdfsbase %rax
	wrfsbase %rsi
	movq %rax, %rsi
	jmp flux_resume_posix_user_irq
SYM_CODE_END(flux_posix_user_entry)
.section .note.GNU-stack,"",@progbits
