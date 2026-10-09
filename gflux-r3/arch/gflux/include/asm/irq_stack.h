/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_GFLUX_IRQ_STACK_H
#define _ASM_GFLUX_IRQ_STACK_H

#include <asm/stack_layout.h>
#include <uapi/gflux/context.h>
#include <uapi/gflux/mpk.h>

/* Shared with the host assembly regression; no C call before saving SIMD.
 * Output: ceiling. Clobbers: saved_rsp, flags. task_top is read-only storage.
 * PAGE_SIZE and REGS_SIZE describe the persistent xstate/canonical regs.
 */
.macro GFLUX_IRQ_STACK_CEILING saved_rsp, ceiling, task_top, pkru=0
	movq \task_top, \ceiling
#ifdef CONFIG_GFLUX_MPK
	/* App PKRU always selects a fresh frame, even with a kernel-looking RSP.
	 * Audited App-PKRU return windows already use the application stack.
	 */
	cmpl $GFLUX_MPK_KERNEL_PKRU, \pkru
	jne .Lirq_fresh\@
#endif
	subq $(THREAD_SIZE - PAGE_SIZE), \ceiling
	cmpq \ceiling, \saved_rsp
	jb .Lirq_fresh\@
	movq \task_top, \ceiling
	cmpq \ceiling, \saved_rsp
	jae .Lirq_fresh\@
	/* A partial syscall prologue can lie above the canonical regs. Keep
	 * both it and the complete canonical slot above the new IRQ frame.
	 */
	subq $REGS_SIZE, \ceiling
	cmpq \ceiling, \saved_rsp
	cmovbq \saved_rsp, \ceiling
	jmp .Lirq_ceiling\@
.Lirq_fresh\@:
	movq \task_top, \ceiling
	subq $REGS_SIZE, \ceiling
.Lirq_ceiling\@:
	subq $GFLUX_CONTEXT_RED_ZONE, \ceiling
.endm
#endif
