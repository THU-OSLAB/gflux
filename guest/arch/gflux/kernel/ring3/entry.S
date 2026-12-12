/* SPDX-License-Identifier: GPL-2.0 */
/* Guest return to the application through the switcher's RUN hypercall. */

#include <linux/linkage.h>
#include <asm/asm-offsets.h>
#include <gflux/linux/switcher.h>

.pushsection .text, "ax"
/*
 * Enter the application of the current task. %rdi: this CPU's thread state
 * page, with frame and kernel_sp set. The guest kernel GS base is the current
 * one; the FS base already is the application's. Returns only if the host
 * thread runs no guest process.
 */
SYM_CODE_START(gflux_run_user)
	rdgsbase %rax
	movq %rax, ST_kernel_gsbase(%rdi)
	movl $GFLUX_HYPERCALL_RUN, %eax
	syscall
	ud2
SYM_CODE_END(gflux_run_user)
.popsection
