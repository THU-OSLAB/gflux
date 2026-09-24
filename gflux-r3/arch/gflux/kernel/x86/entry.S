/* SPDX-License-Identifier: GPL-2.0 */

#include <linux/linkage.h>
#include <asm/asm-offsets.h>
#include <asm/percpu.h>
#include <asm/page.h>
#include <asm/thread_info.h>
#include <asm/x86/uintr.h>
#include <asm/x86/processor-flags.h>
#include <asm/x86/ptrace.h>
#include <asm/r0_call.h>
#include <uapi/gflux/mpk.h>
#include <uapi/asm/unistd_64.h>
#include <uapi/gflux/boot.h>
#include <uapi/gflux/context.h>
#include <uapi/gflux/return.h>
#include <uapi/gflux/abi.h>

#ifdef CONFIG_GFLUX_MPK

/* Each admitted WRPKRU is followed immediately by its value check. The R3
 * image audit rejects every WRPKRU byte sequence outside this explicit list.
 */
.pushsection .rodata.gflux_mpk_gates, "a"
.balign 8
.globl __gflux_mpk_gates
__gflux_mpk_gates:
.popsection

.macro GFLUX_WRPKRU_CHECK value
.Lmpk_gate\@:
	.byte 0x0f, 0x01, 0xef /* wrpkru */
	cmpl $\value, %eax
	jne .Lgflux_mpk_bad_pkru
.pushsection .rodata.gflux_mpk_gates, "a"
	.quad .Lmpk_gate\@, \value
.popsection
.endm

.macro GFLUX_MPK_ENTER_SYSCALL
	/*
	 * A rewritten syscall reaches this entry through call *%rax.  Do not
	 * push WRPKRU operands on the application stack: the call already uses
	 * the top eight bytes of the red zone.  RCX and R11 are syscall-clobbered,
	 * so use them to preserve RAX and pack both halves of RDX while keeping
	 * EAX, ECX and EDX zero for WRPKRU.
	 */
	movq %rax, %r11
	movq %rdx, %rax
	movq %rdx, %rcx
	shlq $32, %rax
	shrq $32, %rcx
	shlq $32, %rcx
	xorl %edx, %edx
	GFLUX_WRPKRU_CHECK GFLUX_MPK_KERNEL_PKRU
	shrq $32, %rax
	movq %rcx, %rdx
	orq %rax, %rdx
	movq %r11, %rax
#ifdef CONFIG_SMP
	/* WRGSBASE is excluded from application code. A segment-selector load
	 * can still clear GS; fail closed before touching per-CPU state.
	 */
	rdgsbase %rcx
	testq %rcx, %rcx
	jz .Lgflux_mpk_bad_pkru
#endif
.endm

.macro GFLUX_MPK_ENTER_SYSCALL_FAST
	movq %rcx, %r10
	movq %rdx, %r11
	xorl %eax, %eax
	xorl %ecx, %ecx
	xorl %edx, %edx
	GFLUX_WRPKRU_CHECK GFLUX_MPK_KERNEL_PKRU
#ifdef CONFIG_SMP
	rdgsbase %rax
	testq %rax, %rax
	jz .Lgflux_mpk_bad_pkru
#endif
	movq %r10, %rcx
	movq %r11, %rdx
.endm


.macro GFLUX_MPK_EXIT_USER
	/* Preserve the value at (%rsp); scratch space is below it. */
	pushq %rax
	pushq %rcx
	pushq %rdx
	movl $GFLUX_MPK_APP_PKRU, %eax
	xorl %ecx, %ecx
	xorl %edx, %edx
	GFLUX_WRPKRU_CHECK GFLUX_MPK_APP_PKRU
	popq %rdx
	popq %rcx
	popq %rax
.endm

.macro GFLUX_MPK_EXIT_USER_FAST
	movq %rax, %r10
	movl $GFLUX_MPK_APP_PKRU, %eax
	xorl %ecx, %ecx
	xorl %edx, %edx
	GFLUX_WRPKRU_CHECK GFLUX_MPK_APP_PKRU
	movq %r10, %rax
.endm

/*
 * A rewritten syscall follows the Linux syscall ABI, so only RCX and R11
 * may be clobbered on return.  Preserve RAX and RDX without using the
 * application red zone while WRPKRU requires EAX, ECX and EDX as operands.
 */
.macro GFLUX_MPK_EXIT_REWRITTEN_SYSCALL
	movq %rax, %r11
	movq %rdx, %rcx
	movl $GFLUX_MPK_APP_PKRU, %eax
	shlq $32, %rdx
	orq %rdx, %rax
	shrq $32, %rcx
	shlq $32, %rcx
	xorl %edx, %edx
	GFLUX_WRPKRU_CHECK GFLUX_MPK_APP_PKRU
	shrq $32, %rax
	movq %rcx, %rdx
	orq %rax, %rdx
	movq %r11, %rax
.endm


.pushsection .text, "ax"
.globl __gflux_mpk_bad_pkru
__gflux_mpk_bad_pkru:
.Lgflux_mpk_bad_pkru:
	ud2
.popsection
#endif


/* Save callee-saved registers */
.macro PUSH_CALLEE
	pushq %rbp
	pushq %rbx
	pushq %r12
	pushq %r13
	pushq %r14
	pushq %r15
.endm

/* Restore callee-saved registers */
.macro POP_CALLEE
	popq %r15
	popq %r14
	popq %r13
	popq %r12
	popq %rbx
	popq %rbp
.endm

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


/* Restore DF only after C has finished. Other flags remain syscall-clobbered;
 * POPFQ here would incorrectly enable single-stepping in the return code.
 */
.macro GFLUX_RESTORE_USER_DF offset
	testq $X86_EFLAGS_DF, \offset(%rsp)
	jz .Ldf_restored\@
	std
.Ldf_restored\@:
.endm

/* No return, just halt the CPU. */
.macro NORET
	hlt
.endm

/*
 * %rdi: prev task
 * %rsi: next task
 */
.pushsection .text, "ax"
SYM_FUNC_START(__switch_to_asm)
	/* This must match the order in inactive_task_frame */
	PUSH_CALLEE
	movq %rsp, TASK_thread_sp(%rdi)
	movq TASK_thread_sp(%rsi), %rsp
	POP_CALLEE
	jmp	__switch_to
SYM_FUNC_END(__switch_to_asm)
.popsection

/*
 * A newly forked process directly context switches into this address.
 *
 * rax: prev task we switched from
 * rbx: kernel thread func (NULL for user thread)
 * r12: kernel thread arg
 */
.pushsection .text, "ax"
SYM_CODE_START(ret_from_fork_asm)
	movq %rax, %rdi		/* prev */
	movq %rsp, %rsi		/* regs */
	movq %rbx, %rdx		/* fn */
	movq %r12, %rcx		/* fn_arg */
	andq $-16, %rsp
	call ret_from_fork
SYM_CODE_END(ret_from_fork_asm)
.popsection

/*
 * Switch from gFlux kernel to user after a syscall.
 *
 * rdi: pt_regs
 */
.pushsection .text, "ax"
SYM_CODE_START(syscall_ret_to_user)
	jmp gflux_syscall_return
	.globl __gflux_syscall_ret_to_user_end
__gflux_syscall_ret_to_user_end:
SYM_CODE_END(syscall_ret_to_user)


/*
 * gFlux Env enters through a regular function call on the kernel stack.
 * regs->uirrv carries the host FS base captured at gflux_syscall_env entry.
 */
SYM_CODE_START(syscall_ret_to_env)
	movq %rdi, %rsp
	POP_ALL
	movq 0x8(%rsp), %r11 /* saved host fsbase in regs->uirrv */
	wrfsbase %r11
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
	cld
	subq $0x18, %rsp /* skip ip, uirrv and orig_ax */
	PUSH_ALL
.endm

#ifdef CONFIG_SMP
/* Zero-based per-CPU symbols are offsets, not RIP-relative image addresses. */
#define PCPU_MEM(symbol) %gs:symbol
.macro PER_CPU_ADDR base reg
	movq $\base, \reg
.endm
#else
#define PCPU_MEM(symbol) %gs:symbol(%rip)
.macro PER_CPU_ADDR base reg
	leaq \base(%rip), \reg
.endm
#endif

.macro PER_CPU_VAR base offset reg
	PER_CPU_ADDR \base, \reg
	movq %gs:\offset(\reg), \reg
.endm

.macro PER_CPU_DIRECT_LOAD base offset dst
	movq PCPU_MEM(\base+\offset), \dst
.endm

.macro UINTR_SAVE_ENTRY
	lock btsq $0, PCPU_MEM(tls_pcpu+PCPU_uintr_entry_busy)
	jnc .Luintr_entry_reserved
	ud2 /* Entry overlap with live UIF clear violates the entry invariant. */
.Luintr_entry_reserved:
	movq %rax, PCPU_MEM(tls_pcpu+PCPU_uintr_entry+UENTRY_rax)
	movq %r10, PCPU_MEM(tls_pcpu+PCPU_uintr_entry+UENTRY_r10)
	movq %r11, PCPU_MEM(tls_pcpu+PCPU_uintr_entry+UENTRY_r11)
#ifdef CONFIG_GFLUX_MPK
	/* r0 has opened kernel PKRU; retain the original domain from its tail. */
	movq %rsi, PCPU_MEM(tls_pcpu+PCPU_uintr_entry+UENTRY_rsi)
	movq GFLUX_NOTIFY_PKRU_OFFSET(%rsp), %r11
	movq %r11, PCPU_MEM(tls_pcpu+PCPU_uintr_entry+UENTRY_pkru)
	movq %rsp, %r11
	movq %r11, PCPU_MEM(tls_pcpu+PCPU_uintr_entry+UENTRY_hw_rsp)
#else
	movq %rsp, PCPU_MEM(tls_pcpu+PCPU_uintr_entry+UENTRY_hw_rsp)
#endif
	PER_CPU_ADDR tls_pcpu+PCPU_uintr_entry, %r10
#ifdef CONFIG_GFLUX_MPK
	movq %gs:UENTRY_rsi(%r10), %rsi
#endif
.endm

.macro UINTR_RELEASE_ENTRY
	lock btrq $0, PCPU_MEM(tls_pcpu+PCPU_uintr_entry_busy)
.endm

/*
 * Select the entry before either path changes the syscall ABI or switches
 * PKRU.  These syscalls need the complete pt_regs frame built by the slow
 * path; all other calls use the same fast helper as the gFlux libc gate.
 *
 * rax: syscall number
 * rdi, rsi, rdx, r10, r8, r9: args 1~6
 */
.pushsection .text, "ax"
SYM_FUNC_START(gflux_syscall_dispatch)
	cmpq $__NR_rt_sigreturn, %rax
	je gflux_syscall
	cmpq $__NR_clone, %rax
	je gflux_syscall
	cmpq $__NR_fork, %rax
	je gflux_syscall
	cmpq $__NR_vfork, %rax
	je gflux_syscall
	cmpq $__NR_clone3, %rax
	je gflux_syscall
	jmp gflux_syscall_rewrite_fast
SYM_FUNC_END(gflux_syscall_dispatch)
.popsection

/*
 * Entry point for syscall from user.
 *
 * rax: syscall number
 * rdi, rsi, rdx, r10, r8, r9: args 1~6
 */
.pushsection .text, "ax"
SYM_FUNC_START(gflux_syscall)
#ifdef CONFIG_GFLUX_MPK
	GFLUX_MPK_ENTER_SYSCALL
#endif
	/* retrieve the kernel stack */
	PER_CPU_VAR tls_pcpu PCPU_stack_top %r11

	/* save user rsp */
	subq $0x8, %r11
	movq %rsp, (%r11)

	/* switch to the kernel stack */
	movq %r11, %rsp

	/* user rsp already saved */
	pushfq /* save rflags */
	cld
	subq $0x18, %rsp /* skip ip, uirrv and orig_ax */
	PUSH_ALL

	movq %rax, %rsi
	movq %rsp, %rdi
	andq $-16, %rsp
	call syscall_entry_slow
	NORET
SYM_FUNC_END(gflux_syscall)
.popsection

/* Application rt_sigreturn enters the Linux syscall path on its protected
 * stack. There is no host signal frame or host rt_sigreturn transition.
 */
.pushsection .text, "ax"
SYM_FUNC_START(gflux_syscall_sigreturn_nostack)
#ifdef CONFIG_GFLUX_MPK
	GFLUX_MPK_ENTER_SYSCALL
#endif
	PER_CPU_VAR tls_pcpu PCPU_stack_top %r11
	subq $0x8, %r11
	leaq -0x8(%rsp), %rax
	movq %rax, (%r11)
	movq %r11, %rsp

	pushfq
	cld
	subq $0x18, %rsp
	PUSH_ALL

	movq $__NR_rt_sigreturn, %rsi
	movq %rsp, %rdi
	andq $-16, %rsp
	call syscall_entry_slow
	NORET
SYM_FUNC_END(gflux_syscall_sigreturn_nostack)
.popsection

/*
 * Entry point for gFlux Env syscalls, already
 * running on a kernel stack.
 *
 * rdi: syscall number
 * rsi, rdx, rcx, r8, r9, 0x8(rsp): args 1~6
 */
.pushsection .text, "ax"
SYM_FUNC_START(gflux_syscall_env)
	movq %rdi, %rax /* save again for syscall_get_nr */
	SYSCALL_PUSH_REGS
	rdfsbase %r10
	movq %r10, 0x80(%rsp) /* stash host fsbase in regs->uirrv */
	movq %rdi, %rsi
	movq %rsp, %rdi
	andq $-16, %rsp
	call syscall_entry_env
	NORET
SYM_FUNC_END(gflux_syscall_env)
.popsection

/*
 * Fast path for syscall from user. We don't build pt_regs on
 * the top of the kernel stack. Syscalls building signal context
 * or cloning task context are not supported in this path.
 *
 * rdi: syscall number
 * rsi, rdx, rcx, r8, r9, 0x8(rsp): args 1~6
 */
.pushsection .text, "ax"
SYM_FUNC_START(gflux_syscall_fast)
#ifdef CONFIG_GFLUX_MPK
	GFLUX_MPK_ENTER_SYSCALL_FAST
#endif
	/* retrieve the kernel stack */
	PER_CPU_VAR tls_pcpu PCPU_stack_top %r11

	/* save user rsp */
	subq $0x8, %r11
	movq %rsp, (%r11)

	/* save arg6 */
	movq 0x8(%rsp), %r10

	/* switch to the kernel stack */
	movq %r11, %rsp

	/*
	 * uintr at this point will not be handled until in_kernel
	 * flag is already set.
	 */

	/* user rsp already saved */
	pushfq /* save rflags */
	cld
	subq $0x18, %rsp /* skip ip, uirrv and orig_ax */
	PUSH_ALL

	/*
	 * We already know that struct pt_regs is 160B, which is
	 * 16B aligned. So we just align the stack with a constant
	 * subq $0x8, %rsp
	 */
	subq $0x8, %rsp
	/* push arg6 */
	pushq %r10

	/* Preserve the CALL register view for signal return and restart. */
	btsq $GFLUX_REGS_SYSCALL_C_ABI_BIT, REG_flags+0x10(%rsp)
	call syscall_entry_fast

	/* restore user rsp */
	addq $0x10, %rsp
	GFLUX_RESTORE_USER_DF REG_flags
	movq REG_rsp(%rsp), %rsp

	/*
	 * We shift the stack pointer in syscall_prepare_regs. REDZONE
	 * will be reserved before entering uintr handler here, so a
	 * uintr at this point is ok.
	 */
	subq $0x8, %rsp

#ifdef CONFIG_GFLUX_MPK
	/* %rsp points at the return address; this macro does not touch it. */
	GFLUX_MPK_EXIT_USER_FAST
#endif

	/* just return without pop all registers */
	ret
	.globl __gflux_syscall_fast_end
__gflux_syscall_fast_end:
SYM_FUNC_END(gflux_syscall_fast)
.popsection

/*
 * Fast entry for a rewritten syscall.  Unlike gflux_syscall_fast, this accepts
 * the Linux syscall ABI and restores every register that SYSCALL preserves.
 *
 * rax: syscall number
 * rdi, rsi, rdx, r10, r8, r9: args 1~6
 */
.pushsection .text, "ax"
SYM_FUNC_START(gflux_syscall_rewrite_fast)
#ifdef CONFIG_GFLUX_MPK
	GFLUX_MPK_ENTER_SYSCALL
#endif
	/* retrieve the kernel stack */
	PER_CPU_VAR tls_pcpu PCPU_stack_top %r11

	/* save user rsp */
	subq $0x8, %r11
	movq %rsp, (%r11)

	/* switch to the kernel stack and build pt_regs */
	movq %r11, %rsp
	pushfq
	cld
	subq $0x18, %rsp
	PUSH_ALL

	/* Convert the Linux syscall ABI to syscall_entry_fast's C ABI. */
	movq %r9, %r11
	movq %r8, %r9
	movq %r10, %r8
	movq %rdx, %rcx
	movq %rsi, %rdx
	movq %rdi, %rsi
	movq %rax, %rdi

	/* Keep the 160-byte pt_regs frame 16-byte aligned. */
	subq $0x8, %rsp
	pushq %r11
	call syscall_entry_fast

	/* Restore the raw-syscall register contract with RAX as the result. */
	addq $0x10, %rsp
	movq %rax, REG_rax(%rsp)
	POP_ALL
	GFLUX_RESTORE_USER_DF (REG_flags-REG_orig_ax)
	addq $0x20, %rsp /* skip orig_ax, uirrv, ip and flags */
	movq (%rsp), %rsp
	subq $0x8, %rsp
	btrq $63, (%rsp)

#ifdef CONFIG_GFLUX_MPK
	GFLUX_MPK_EXIT_REWRITTEN_SYSCALL
#endif
	ret
	.globl __gflux_syscall_rewrite_fast_end
__gflux_syscall_rewrite_fast_end:
SYM_FUNC_END(gflux_syscall_rewrite_fast)
.popsection

/*
 * Perform syscall on host.
 *
 * rdi: syscall number
 * rsi, rdx, rcx, r8, r9, 0x8(rsp): args 1~6
 */
.pushsection .text, "ax"
SYM_FUNC_START(host_syscall)
	/* R0 reports unmigrated host operations explicitly; never execute the
	 * host ABI's SYSCALL instruction inside the R3 kernel.
	 */
	movq $GFLUX_R0_SYSCALL_UNSUPPORTED_HOST, %rax
	GFLUX_R0_SYSCALL_GATE
	ret
SYM_FUNC_END(host_syscall)
.popsection

.pushsection .text, "ax"
SYM_CODE_START(gflux_uintr_handler)

	/*
	 * The hardware return frame can end exactly at the bottom of a mapped
	 * gFlux stack page.  Do not push even one word there.  Atomically reserve
	 * the per-CPU scratch without clobbering any interrupted register,
	 * then save the three scratch GPRs and the hardware-frame pointer there.
	 * Real and synthetic UINTR entry both start with live UIF clear, so the
	 * scratch is released before any later handler work can admit nesting.
	 */
.Luintr_save_entry:
	UINTR_SAVE_ENTRY

	/*
	 * Save the interrupted runtime FSBASE before the C handler can schedule
	 * or switch gFlux tasks.  r10 now addresses this entry's reserved scratch;
	 * all following scratch accesses use %gs and remain isolated from nesting.
	 */
	rdfsbase %rax
	movq %rax, %gs:UENTRY_fsbase(%r10)

	PER_CPU_DIRECT_LOAD tls_pcpu PCPU_uintr_stack_top %r11

.Luintr_select_stack:
	movq %gs:UENTRY_hw_rsp(%r10), %rax
	/* A temporary r0 landing stack is not the interrupted task stack.
	 * A nested entry after detach must grow below the saved task RSP.
	 */
	movq 0x18(%rax), %rax
	subq $(THREAD_SIZE / 2), %r11
	cmpq %r11, %rax
	jb .Luintr_use_stack_top
	addq $(THREAD_SIZE / 2), %r11
	cmpq %r11, %rax
	jb .Luintr_build_regs

.Luintr_use_stack_top:
	PER_CPU_DIRECT_LOAD tls_pcpu PCPU_uintr_stack_top %r11
	movq %r11, %rsp
	jmp .Luintr_have_stack

.Luintr_build_regs:
	subq $GFLUX_CONTEXT_RED_ZONE, %rax
	movq %rax, %rsp
	jmp .Luintr_have_stack

.Luintr_have_stack:
	subq $0x28, %rsp /* orig_ax + copied uirrv/ip/flags/sp */
	PUSH_ALL

	/* Restore the registers we used before PUSH_ALL. */
	movq %gs:UENTRY_r11(%r10), %r11
	movq %r11, REG_r11(%rsp)
	movq %gs:UENTRY_r10(%r10), %r11
	movq %r11, REG_r10(%rsp)
	movq %gs:UENTRY_rax(%r10), %r11
	movq %r11, REG_ax(%rsp)

	/* Stash this frame's interrupted FSBASE in pt_regs.orig_ax. */
	movq %gs:UENTRY_fsbase(%r10), %r11
	movq %r11, REG_orig_ax(%rsp)

	/* Copy the hardware UINTR return frame into the synthetic pt_regs. */
	movq %gs:UENTRY_hw_rsp(%r10), %r11
	movq 0x00(%r11), %r11
	movq %r11, REG_uirrv(%rsp)
	movq %gs:UENTRY_hw_rsp(%r10), %r11
	movq 0x08(%r11), %r11
	movq %r11, REG_ip(%rsp)
	movq %gs:UENTRY_hw_rsp(%r10), %r11
	movq 0x10(%r11), %r11
	movq %r11, REG_flags(%rsp)
	movq %gs:UENTRY_hw_rsp(%r10), %r11
	movq 0x18(%r11), %r11
	movq %r11, REG_rsp(%rsp)
#ifdef CONFIG_GFLUX_MPK
	movl %gs:UENTRY_pkru(%r10), %esi
#endif
	UINTR_RELEASE_ENTRY

	/*
	 * Each asynchronous entry owns an aligned, full-size xstate image below
	 * its pt_regs. Keep it outside the C frame and above the handler stack so
	 * nested entries and a later task switch cannot reuse a live image.
	 */
	movq %rsp, %rdi
	andq $-64, %rsp
	subq $PAGE_SIZE, %rsp
#ifdef CONFIG_GFLUX_MPK
	movq %rsp, %rdx
#else
	movq %rsp, %rsi
#endif
	/* UINTR clears TF/RF, but C string operations also require DF clear. */
	cld
	call uintr_handler
	NORET

SYM_CODE_END(gflux_uintr_handler)
.popsection

/*
 * UINTR handler switches into this address.
 *
 * rdi: UINTR context
 */
.pushsection .text, "ax"
SYM_CODE_START(__ret_from_uintr)
	jmp gflux_notify_return
SYM_CODE_END(__ret_from_uintr)
.popsection

/*
 * R0 has released the receiver claim and R3 has captured the interrupted
 * state. Generic user-exit work can schedule with task-owned registers;
 * the software IRQ protocol governs nested delivery.
 *
 * rdi: protected user-exit context with the register and fault snapshots
 */
.pushsection .text, "ax"
SYM_CODE_START(__ret_from_uintr_user_exit)
	jmp gflux_uintr_user_exit
SYM_CODE_END(__ret_from_uintr_user_exit)
.popsection

/*
 * Software UIRET: publish ENABLED in a known return window, then restore and
 * jump locally. Any R0 interrupt in the committed range completes the saved
 * target context FIRST; it never delegates the half-restored trampoline.
 * RDI=POP operands, ESI=PKRU, RDX=FSBASE, RCX=notify or NULL,
 * R8=App CPU-tail index (cpu*GFLUX_RETURN_VARIANTS + injection variant).
 * Kernel returns share one GS-relative tail and do not use this index.
 */
.pushsection .text, "ax"
SYM_CODE_START(gflux_return_local)
	wrfsbase %rdx
	movq %rdi, %rsp
	testq %rcx, %rcx
	jz __gflux_return_committed
	/* State has only one writer CPU. A sender always issues an ordered IPI. */
	orq $1, (%rcx)
	.globl __gflux_return_committed
__gflux_return_committed:
	testq %rcx, %rcx
	jz .Lreturn_select
	cmpq $0, 8(%rcx)
	jne .Lreturn_pending
.Lreturn_select:
#ifdef CONFIG_GFLUX_MPK
	testl %esi, %esi
	jz .Lreturn_kernel
	cmpl $GFLUX_MPK_APP_PKRU, %esi
	jne .Lgflux_mpk_bad_pkru
	shlq $7, %r8
	leaq .Lreturn_app_tails(%rip), %rax
	addq %r8, %rax
	jmp *%rax
#endif
.Lreturn_kernel:
	jmp .Lreturn_kernel_tail
.Lreturn_pending:
	movq $GFLUX_R0_SYSCALL_RETURN_POLL, %rax
	GFLUX_R0_SYSCALL_GATE
	ud2 /* R0 completes the committed target; this continuation is abandoned. */

.macro RETURN_PROBE phase, probe
	.if \phase == \probe
		movl $\phase, %edi /* Diagnostic only; the protected record restores RDI. */
		movq $GFLUX_R0_SYSCALL_RETURN_POLL, %rax
		GFLUX_R0_SYSCALL_GATE
		ud2
	.endif
.endm

.macro LOCAL_RETURN_TAIL cpu, probe, app
.Lreturn_tail_start\@:
	RETURN_PROBE 1, \probe
	.if \app
#ifdef CONFIG_GFLUX_MPK
		movl $GFLUX_MPK_APP_PKRU, %eax
		xorl %ecx, %ecx
		xorl %edx, %edx
		GFLUX_WRPKRU_CHECK GFLUX_MPK_APP_PKRU
#endif
	.endif
	RETURN_PROBE 2, \probe
	popq %r15
	popq %r14
	popq %r13
	popq %r12
	popq %r11
	popq %r10
	popq %r9
	popq %r8
	RETURN_PROBE 3, \probe
	popq %rdi
	popq %rsi
	popq %rbp
	popq %rbx
	popq %rdx
	popq %rcx
	popq %rax
	popfq
	RETURN_PROBE 4, \probe
	popq %rsp
	RETURN_PROBE 5, \probe
	.if \app
		jmp *0x100000 + GFLUX_RETURN_HEADER_OFFSET + (\cpu * GFLUX_RETURN_TARGET_STRIDE)
	.else
		jmp *PCPU_MEM(gflux_return_record+RETURN_ip)
	.endif
	.org .Lreturn_tail_start\@ + GFLUX_RETURN_TAIL_STRIDE, 0x90
.endm

/* GS selects the protected kernel target without a live scratch register.
 * Only App tails need CPU-specific addresses: App PKRU cannot read per-CPU
 * kernel data, so their targets remain in the mm-private read-only mapping.
 */
.balign GFLUX_RETURN_TAIL_STRIDE
.Lreturn_kernel_tail:
LOCAL_RETURN_TAIL 0, 0, 0
#ifdef CONFIG_GFLUX_MPK
.balign GFLUX_RETURN_TAIL_STRIDE
.Lreturn_app_tails:
.set return_cpu, 0
.rept RETURN_CPUS
	.set return_probe, 0
	.rept GFLUX_RETURN_VARIANTS
		LOCAL_RETURN_TAIL return_cpu, return_probe, 1
		.set return_probe, return_probe + 1
	.endr
	.set return_cpu, return_cpu + 1
.endr
#endif
.globl __gflux_return_end
__gflux_return_end:
SYM_CODE_END(gflux_return_local)
.popsection

/* R0 enters the user-space Linux runtime through this sole boot entry. */
.pushsection .text, "ax"
SYM_CODE_START(gflux_entry)
	cld
#ifdef CONFIG_SMP
	movl BOOT_cpu_id(%rdi), %ebx
	testl %ebx, %ebx
	jnz .Lgflux_secondary
#endif
	movq %rdi, %rbx /* Boot-info pointer survives the GS syscall arguments. */
#ifdef CONFIG_SMP
	movabsq $__per_cpu_load, %rax
	movq %rax, __per_cpu_offset(%rip)
#else
	xorl %eax, %eax
#endif
	movq %rax, %rdi
	movl $GFLUX_R0_SYSCALL_SET_GSBASE, %eax
	GFLUX_R0_SYSCALL_GATE
	testq %rax, %rax
	jne .Lgflux_boot_gs_rejected
	movq %rbx, %rdi
	leaq init_stack + THREAD_SIZE - PAGE_SIZE(%rip), %rsp
	xorq %rbp, %rbp
	call gflux_start
#ifdef CONFIG_SMP
.Lgflux_secondary:
	cmpl $CONFIG_NR_CPUS, %ebx
	jae .Lgflux_boot_gs_rejected
	leaq gflux_secondary_stack(%rip), %rdx
.Lgflux_secondary_wait:
	/* Aligned MOV is the acquire half of smp_store_release on x86.
	 * No stack/per-CPU access before the boot CPU publishes the idle task. */
	movq (%rdx,%rbx,8), %r12
	testq %r12, %r12
	jnz .Lgflux_secondary_ready
	pause
	jmp .Lgflux_secondary_wait
.Lgflux_secondary_ready:
	/* The boot CPU has adopted Linux's common kernel page-table root.
	 * Leave the bootstrap root before accessing newly allocated mappings. */
	xorl %edi, %edi
	movl $GFLUX_R0_SYSCALL_MM_SWITCH, %eax
	GFLUX_R0_SYSCALL_GATE
	testq %rax, %rax
	jne .Lgflux_boot_gs_rejected
	movq %r12, %rsp
	leaq __per_cpu_offset(%rip), %rax
	movq (%rax,%rbx,8), %rdi
	movl $GFLUX_R0_SYSCALL_SET_GSBASE, %eax
	GFLUX_R0_SYSCALL_GATE
	testq %rax, %rax
	jne .Lgflux_boot_gs_rejected
	movl %ebx, %edi
	xorq %rbp, %rbp
	call start_secondary
#endif
.Lgflux_boot_gs_rejected:
	ud2
SYM_CODE_END(gflux_entry)

.popsection

#ifdef CONFIG_GFLUX_MPK
.pushsection .rodata.gflux_mpk_gates, "a"
.globl __gflux_mpk_gates_end
__gflux_mpk_gates_end:
.popsection
#endif
