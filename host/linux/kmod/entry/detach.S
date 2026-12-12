/* SPDX-License-Identifier: GPL-2.0 */
/* Linux already owns the active mm. Resolve the guest BIND convention
 * through the control descriptor. Leave every ordinary syscall intact,
 * including the argument registers and the Linux return address.
 */
#include <linux/linkage.h>
#include <asm/asm-offsets.h>
#include <asm/ibt.h>
#include <asm/unwind_hints.h>
#include <asm/unistd.h>
#include <gflux/linux/switcher.h>

.text
SYM_CODE_START(gflux_switcher_syscall)
	UNWIND_HINT_ENTRY
	ENDBR
	cmpq	$GFLUX_HYPERCALL_BIND, %rax
	jne	.Llinux
	movl	$__NR_ioctl, %eax
.Llinux:
	jmp	__SCT__gflux_host_syscall
SYM_CODE_END(gflux_switcher_syscall)
