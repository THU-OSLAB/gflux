/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Switch between the guest kernel and its application without leaving
 * either for the host.
 *
 * The guest kernel runs unprivileged in the host process on the host page
 * table. The application runs unprivileged on its own page table, with in_app
 * set. The switcher's SYSCALL entry is loaded while the host thread is
 * scheduled; the switcher's IDT is mapped only by an application page table
 * (see gflux_map_kernel_half()), so the guest kernel and host kernel keep the
 * host IDT for every exception and interrupt.
 *
 *  - SYSCALL from the application writes its registers into the state page and
 *    returns directly to the guest kernel exit point.
 *  - SYSCALL from the guest kernel with RAX = GFLUX_HYPERCALL_RUN enters the
 *    application with the registers in the state page; any other SYSCALL from
 *    the guest kernel goes to the host SYSCALL entry.
 *  - An exception in the application does the same as an application SYSCALL.
 *  - An external interrupt in the application stops it and enters the host
 *    handler as if it had interrupted the guest kernel at its exit point.
 *  - NMI, #DB, #MC and #DF keep the host IDT gates.
 *  - An exception from the host kernel under the application root (for example
 *    host code in an NMI handler) takes the host gate unchanged.
 *
 * The direct switch paths keep the application registers in the state page and
 * use straight-line code only: no RET and no indirect branch runs in the host
 * kernel on them. Application and guest kernel isolation against branch
 * prediction attacks is therefore left to the guest kernel (IBPB, RSB and VERW
 * are not issued on those switches).
 *
 * Paths that do run C or an indirect branch in the host kernel - consuming the
 * publish batch in RUN and forwarding an application interrupt to the host -
 * first run the host user-entry mitigations (IBRS_ENTER, UNTRAIN_RET,
 * CLEAR_BRANCH_HISTORY). RUN applies IBRS_EXIT and CLEAR_CPU_BUFFERS before
 * returning. The forwarded IRQ keeps entry protection until Linux returns. The
 * host handler is entered with JMP_NOSPEC, and the static call below is a
 * direct jump, so no unprotected indirect branch exists on the forwarding path.
 *
 * Interrupts stay disabled from entry until the final IRETQ or SYSRETQ.
 */
#include <linux/linkage.h>
#include <linux/errno.h>
#include <asm/asm-offsets.h>
#include <asm/frame.h>
#include <asm/percpu.h>
#include <asm/segment.h>
#include <asm/processor-flags.h>
#include <asm/irq_vectors.h>
#include <asm/trapnr.h>
#include <asm/unistd.h>
#include <asm/nospec-branch.h>
#include <asm/msr.h>
#include <asm/ibt.h>
#include <asm/smap.h>
#include <gflux/switcher.h>
#include "switcher.h"
#include "entry/asm.h"

/*
 * Return to the guest kernel on the host page table. The FS base stays the
 * application's: the guest kernel runs with it loaded. In: host kernel GS.
 * Out: %ecx = CANONICAL shift. Clobbers %rax. Inlined into every direct switch
 * path so no RET executes in the host kernel there.
 */
.macro SWITCHER_LEAVE_APP
	movq SW(SW_HOST_CR3), %rax
	movq %rax, %cr3
	movb $0, SW(SW_IN_APP)
	movzbl gflux_switcher_va_shift(%rip), %ecx
.endm

/*
 * Application IDT stubs (one 64-byte cache line per vector). The switcher IDT
 * is only mapped by an application page table. A user-mode event there comes
 * from the application. A host-kernel event comes from host code running while
 * the application root is loaded (NMI handlers reading the application stack
 * for perf callchains, WARN, or int3 text patching) and goes unchanged to the
 * host's own gate through the stub's direct jump. NMI/#DB/#MC/#DF keep their
 * host gates.
 *
 * `.org` enforces every sub-region bound at assembly time (overflowing any
 * slot fails the build with "attempt to move .org backwards").
 */
.macro SWITCHER_STUB vector
	.if \vector < 32 && SW_HAS_ERROR(\vector)
	sw_frame = 8
	.else
	sw_frame = 0
	.endif
	/*
	 * A function symbol per stub makes the target of an IDT gate a valid
	 * objtool entry point even without IBT (ENDBR is empty then).
	 */
	.type gflux_stub_\@, @function
gflux_stub_\@:
	ENDBR
	testb $3, sw_frame+8(%rsp)
	jz .Lgate_\@
	.if sw_frame == 0
	pushq $0
	.endif
	pushq $\vector
	jmp gflux_switcher_trap
	.size gflux_stub_\@, . - gflux_stub_\@
	.if \vector >= 32
	/*
	 * Each host IRQ has a direct tail jump. Its landing pad clears the
	 * module address used for JMP_NOSPEC before Linux saves pt_regs.
	 */
	.org gflux_stub_\@ + SW_IRQ_LANDING, 0x90
	.type gflux_irq_landing_\@, @notype
gflux_irq_landing_\@:
	UNWIND_HINT_IRET_REGS
	ENDBR
	xorl %eax, %eax
	swapgs
	.org gflux_stub_\@ + SW_IRQ_TRAMP, 0x90
	.size gflux_irq_landing_\@, . - gflux_irq_landing_\@
	.else
	.org gflux_stub_\@ + SW_IRQ_TRAMP, 0x90
	.endif
	/*
	 * The direct jump to this vector's host gate, patched at load as a
	 * static call site. Host-kernel events take it with the hardware frame
	 * unchanged; host IRQs reach it through the landing pad.
	 */
	.type gflux_host_gate_\@, @notype
gflux_host_gate_\@:
.Lgate_\@:
	UNWIND_HINT_IRET_REGS offset=sw_frame
	.byte 0xe9
	.long gflux_uninstalled_gate - (. + 4)
	.org gflux_stub_\@ + SW_STUB_SIZE, 0x90
	.size gflux_host_gate_\@, . - gflux_host_gate_\@
.endm
	.text

SYM_CODE_START(gflux_switcher_syscall)
	UNWIND_HINT_ENTRY
	ENDBR
	swapgs
	FENCE_SWAPGS_USER_ENTRY
	testb $1, SW(SW_IN_APP)
	jnz .Lapp_syscall
	cmpq $GFLUX_HYPERCALL_RUN, %rax
	je .Lrun
	/*
	 * The guest kernel's own SYSCALL. This is the same shape as the first
	 * instructions of the host's entry_SYSCALL_64: swapgs, a test and a
	 * direct jump. The static call trampoline is patched to the host entry,
	 * which then runs its own entry mitigations; there is no RET and no
	 * indirect branch here.
	 */
	swapgs
	jmp __SCT__gflux_host_syscall

.Lapp_syscall:
	movq %rsp, SW(SW_SCRATCH)
	movq SW(SW_STATE), %rsp
	addq $ST_FRAME_TOP, %rsp
	pushq SW(SW_SCRATCH)		/* sp */
	pushq %r11			/* flags */
	pushq %rcx			/* ip */
	pushq %rax			/* orig_ax */
	pushq %rax			/* ax */
	PUSH_USER_REST
	movq %rsp, %rbx
	movq $SW_EXIT_SYSCALL, ST_EXIT(%rbx)
	SWITCHER_LEAVE_APP
	SWITCHER_GS_TO_GUEST
	jmp gflux_switcher_to_kernel

.Lrun:
	movq SW(SW_STATE), %rax
	movl ST_ROOT_ID(%rax), %esi
	testl %esi, %esi
	jz .Lno_app
	movq %rax, %rbx
	movl ST_PUBLISH_COUNT(%rbx), %edi
	testl %edi, %edi
	jnz .Lprepare
	cmpl SW(SW_KEY), %esi
	je .Lrun_enter
.Lprepare:
	/* Resolve a changed root and publish against that same reference. */
	movq PER_CPU_VAR(pcpu_hot + X86_top_of_stack), %rsp
	UNWIND_HINT_END_OF_STACK
	/* Keep the host task's pt_regs as the last userspace frame. */
	subq	$PTREGS_SIZE, %rsp
	ENCODE_FRAME_POINTER
	SWITCHER_MITIGATION_ENTER
	call gflux_switcher_prepare
	SWITCHER_MITIGATION_EXIT
	xorl	%ebp, %ebp
	/* Do not expose the C ABI's scratch registers on a guest exit. */
	xorl %edi, %edi
	xorl %esi, %esi
	xorl %r8d, %r8d
	xorl %r9d, %r9d
	xorl %r10d, %r10d
	UNWIND_HINT_UNDEFINED
	cmpl $0, SW(SW_KEY)
	je .Lbad_ip
.Lrun_enter:
	UNWIND_HINT_UNDEFINED
	/* An event posted since the guest last looked stops the application at once. */
	cmpq $0, ST_PENDING(%rbx)
	jne .Lpending
	/* The guest may rewrite the state page meanwhile; read each value once. */
	movzbl gflux_switcher_va_shift(%rip), %ecx
	movq ST_IP(%rbx), %r8
	movq %r8, %rdx
	CANONICAL %rdx
	cmpq %r8, %rdx
	jne .Lbad_ip
	movq ST_SP(%rbx), %r9
	movq %r9, %rdx
	CANONICAL %rdx
	cmpq %r9, %rdx
	jne .Lbad_sp

	movq ST_GSBASE(%rbx), %rsi
	CANONICAL %rsi
	movq SW(SW_SELF), %rdi

	/* A new tag or shootdown leaves NOFLUSH clear for this load.
	 * The CPU-local retain mask is zero if Linux also uses PCID 0.
	 */
	movq SW(SW_APP_CR3), %rax
	movq SW(SW_RETAIN), %rdx
	orq %rdx, SW(SW_APP_CR3)
	movq %rax, %cr3
	movb $1, SW(SW_IN_APP)
	/*
	 * Last per-CPU access. Swap to the user GS (the guest kernel's base,
	 * saved in the state page) and replace it with the application's.
	 */
	swapgs
	wrgsbase %rsi

	movq ST_FLAGS(%rbx), %rax
	andq $USER_FLAGS, %rax
	orq $(X86_EFLAGS_IF | X86_EFLAGS_FIXED), %rax
	SYSRET_APP .Liret_app
.Liret_app:
	leaq SW_IRET_END(%rdi), %rsp
	pushq $__USER_DS
	pushq %r9
	pushq %rax
	pushq $__USER_CS
	pushq %r8
	movq %rbx, %rax
	movq 0*8(%rax), %r15
	movq 1*8(%rax), %r14
	movq 2*8(%rax), %r13
	movq 3*8(%rax), %r12
	movq 4*8(%rax), %rbp
	movq 5*8(%rax), %rbx
	movq 6*8(%rax), %r11
	movq 7*8(%rax), %r10
	movq 8*8(%rax), %r9
	movq 9*8(%rax), %r8
	movq 10*8(%rax), %rcx
	movq 11*8(%rax), %rdx
	movq 12*8(%rax), %rsi
	movq 13*8(%rax), %rdi
	movq 14*8(%rax), %rax
	iretq

	/* IRET would fault in the host kernel; report what the CPU reports. */
.Lbad_sp:
	movq $12, ST_VECTOR(%rbx)
	jmp .Lbad_state
.Lbad_ip:
	movq $13, ST_VECTOR(%rbx)
.Lbad_state:
	movq $SW_EXIT_EXCEPTION, ST_EXIT(%rbx)
	movq $0, ST_ERROR(%rbx)
	movq $0, ST_ADDRESS(%rbx)
	jmp gflux_switcher_resume_kernel

.Lpending:
	movq $SW_EXIT_EVENT, ST_EXIT(%rbx)
	jmp gflux_switcher_resume_kernel

	/* This host thread has no application page table. */
.Lno_app:
	movq $-ENOEXEC, %rax
	swapgs
	sysretq
SYM_CODE_END(gflux_switcher_syscall)

/*
 * Application exception or external interrupt. Stack: vector, error (0 for an
 * interrupt), hardware frame. The stub forwarded host-kernel events to the host
 * gate, so this is always an application event. Exceptions return to the guest
 * kernel; interrupts stop the application and enter the host handler as if it
 * had interrupted the guest kernel at its exit point.
 */
SYM_CODE_START_LOCAL(gflux_switcher_trap)
	UNWIND_HINT_UNDEFINED
	swapgs
	FENCE_SWAPGS_USER_ENTRY
	ASM_CLAC
	movq %rax, SW(SW_SCRATCH)
	movq %rsp, %rax
	movq SW(SW_STATE), %rsp
	addq $ST_FRAME_TOP, %rsp
	pushq 5*8(%rax)			/* sp */
	pushq 4*8(%rax)			/* flags */
	pushq 2*8(%rax)			/* ip */
	pushq $-1			/* orig_ax */
	pushq SW(SW_SCRATCH)		/* ax */
	PUSH_USER_REST
	movq %rsp, %rbx
	movq %rax, %r12
	movq 0*8(%r12), %rcx
	cmpq $32, %rcx
	jae .Ltrap_host
	movq %rcx, ST_VECTOR(%rbx)
	movq 1*8(%r12), %rax
	movq %rax, ST_ERROR(%rbx)
	xorl %eax, %eax
	cmpq $X86_TRAP_PF, %rcx
	jne 1f
	movq %cr2, %rax
1:	movq %rax, ST_ADDRESS(%rbx)
	movq $SW_EXIT_EXCEPTION, ST_EXIT(%rbx)
	SWITCHER_LEAVE_APP
	SWITCHER_GS_TO_GUEST
	jmp gflux_switcher_to_kernel

.Ltrap_host:
	movq $SW_EXIT_EVENT, ST_EXIT(%rbx)
	SWITCHER_LEAVE_APP
	SWITCHER_GS_TO_GUEST
	/* The host entry below runs on the switcher GS; its landing pad swaps back. */
	swapgs
	/* Host-kernel work below uses the host user-entry mitigations (clobbers %ecx). */
	movq %r12, %rsp
	SWITCHER_MITIGATION_ENTER
	movq ST_KERNEL_ENTRY(%rbx), %rax
	movzbl gflux_switcher_va_shift(%rip), %ecx
	CANONICAL %rax
	movq %rax, 2*8(%r12)
	movq $(X86_EFLAGS_IF | X86_EFLAGS_FIXED), 4*8(%r12)
	movq ST_KERNEL_SP(%rbx), %rax
	CANONICAL %rax
	movq %rax, 5*8(%r12)
	/* The host IRQ return path performs the user-exit mitigations. */
	movq 0*8(%r12), %rcx
	leaq 2*8(%r12), %rsp
	CLEAR_SCRATCH
	imulq $SW_STUB_SIZE, %rcx, %rax
	leaq gflux_switcher_stubs+SW_IRQ_LANDING(%rax), %rax
	JMP_NOSPEC rax
SYM_CODE_END(gflux_switcher_trap)

/*
 * Application IDT stubs (one 64-byte cache line per vector, 4 pages total).
 * Only the cloned application IDT page in gflux_map_kernel_half() points at
 * these stubs; gate offsets and host-gate jumps are populated in idt.c.
 */
	.pushsection .text.stubs, "ax"
	.balign SW_STUB_SIZE
SYM_CODE_START(gflux_switcher_stubs)
	UNWIND_HINT_UNDEFINED
	vector = 0
	.rept 256
	SWITCHER_STUB vector
	vector = vector + 1
	.endr
SYM_CODE_END(gflux_switcher_stubs)
SYM_CODE_START_LOCAL(gflux_uninstalled_gate)
	UNWIND_HINT_UNDEFINED
	ud2
SYM_CODE_END(gflux_uninstalled_gate)
	.popsection

/*
 * Resume the guest kernel at its exit point.
 * In: %rbx = state page.
 *  - gflux_switcher_resume_kernel: entered on the switcher GS (with the guest
 *    kernel's base in the user GS slot); swaps GS and loads va_shift into %ecx.
 *  - gflux_switcher_to_kernel: entered with the guest kernel's GS already
 *    loaded and %ecx = gflux_switcher_va_shift (from SWITCHER_LEAVE_APP).
 * SYSRET to a non-canonical RIP faults in the host kernel, so the entry point
 * is made canonical first.
 */
SYM_CODE_START_LOCAL(gflux_switcher_resume_kernel)
	UNWIND_HINT_UNDEFINED
	swapgs
	movzbl gflux_switcher_va_shift(%rip), %ecx
SYM_INNER_LABEL(gflux_switcher_to_kernel, SYM_L_LOCAL)
	UNWIND_HINT_UNDEFINED
	movq ST_KERNEL_ENTRY(%rbx), %rax
	CANONICAL %rax
	movq %rax, %rcx
	movq $(X86_EFLAGS_IF | X86_EFLAGS_FIXED), %r11
	movq ST_KERNEL_SP(%rbx), %rsp
	CLEAR_SCRATCH
	sysretq
SYM_CODE_END(gflux_switcher_resume_kernel)
