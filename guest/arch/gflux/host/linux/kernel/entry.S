/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Host/linux call path into the guest kernel. The host process calls
 * gflux_syscall_env() to run a guest system call on the host thread's stack;
 * the application entry/exit points live in the shared arch/gflux/kernel/.
 */
#include <linux/linkage.h>
#include <asm/asm-offsets.h>
#include <asm/percpu.h>
#include <asm/page.h>
#include <uapi/asm/unistd_64.h>

/*
 * All CPUs enter from an ordinary host call. Keep its callee-saved
 * registers and FS base on that thread's stack. The seven pushes also
 * align the stack for the call into C. Shutdown can run on a task stack.
 */
.pushsection .init.text, "ax"
SYM_FUNC_START(gflux_guest_image_start)
	pushq %rbp
	pushq %rbx
	pushq %r12
	pushq %r13
	pushq %r14
	pushq %r15
	rdfsbase %rax
	pushq %rax
	movq %rsp, %rcx
	call gflux_start_kernel
	/* Return an early boot error in EAX. */
	jmp .Lrestore_host
SYM_FUNC_END(gflux_guest_image_start)
.popsection

/* Keep the return path outside the discarded init sections. */
SYM_FUNC_START(gflux_return_to_host)
	movq %rdi, %rsp
	xorl %eax, %eax
.Lrestore_host:
	popq %rcx
	wrfsbase %rcx
	popq %r15
	popq %r14
	popq %r13
	popq %r12
	popq %rbx
	popq %rbp
	ret
SYM_FUNC_END(gflux_return_to_host)

/* Save all registers except RSP */
.macro PUSH_ALL
	pushq %rax
	pushq %rdi
	pushq %rsi
	pushq %rdx
	pushq %rcx
	pushq %r8
	pushq %r9
	pushq %r10
	pushq %r11
	pushq %rbx
	pushq %rbp
	pushq %r12
	pushq %r13
	pushq %r14
	pushq %r15
.endm

/* Restore all registers except RSP */
.macro POP_ALL
	popq %r15
	popq %r14
	popq %r13
	popq %r12
	popq %rbp
	popq %rbx
	popq %r11
	popq %r10
	popq %r9
	popq %r8
	popq %rcx
	popq %rdx
	popq %rsi
	popq %rdi
	popq %rax
.endm

/* No return, just halt the CPU. */
.macro NORET
	hlt
.endm

.pushsection .text, "ax"
/* The host process called gflux_syscall_env(); return to its caller. */
SYM_CODE_START(syscall_ret_to_env)
	movq %rdi, %rsp
	POP_ALL
	movq 0x10(%rsp), %r11 /* saved user ip */
	movq 0x20(%rsp), %rsp /* saved user sp, already past call return addr */
	subq $0x8, %rsp
	movq %r11, (%rsp)
	ret
SYM_CODE_END(syscall_ret_to_env)
.popsection

.macro SYSCALL_PUSH_REGS
	pushq %rsp
	pushfq /* save rflags */
	subq $0x18, %rsp /* skip ip, irq_vector and orig_ax */
	PUSH_ALL
.endm

/*
 * Entry point for gflux Env syscalls, already
 * running on a kernel stack.
 *
 * rdi: syscall number
 * rsi, rdx, rcx, r8, r9, 0x8(rsp): args 1~6
 */
.pushsection .text, "ax"
SYM_FUNC_START(gflux_syscall_env)
	movq %rdi, %rax /* save again for syscall_get_nr */
	SYSCALL_PUSH_REGS
	movq %rdi, %rsi
	movq %rsp, %rdi
	andq $-16, %rsp
	call syscall_entry_env
	NORET
SYM_FUNC_END(gflux_syscall_env)
.popsection
