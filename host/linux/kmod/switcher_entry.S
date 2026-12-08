/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Switch between the guest kernel and its application without leaving
 * either for the host.
 *
 * The guest kernel runs in ring 3 of the host process on the host page table.
 * The application runs in ring 3 on its own page table, with in_app set. The
 * switcher's SYSCALL entry is loaded while the host thread is scheduled; the
 * switcher's IDT is mapped only by an application page table (see
 * gflux_switcher_aspace_init()), so the guest kernel and ring 0 keep the host
 * IDT for every exception and interrupt.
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
 *  - An exception from ring 0 under the application root (host code in an NMI
 *    handler) takes the host gate unchanged.
 *
 * The direct switch paths keep the application registers in the state page and
 * use straight-line code only: no RET and no indirect branch runs in ring 0 on
 * them. Application and guest kernel isolation against branch prediction
 * attacks is therefore left to the guest kernel (IBPB, RSB and VERW are not
 * issued on those switches).
 *
 * Paths that do run C or an indirect branch in ring 0 - consuming the publish
 * batch in RUN and forwarding an application interrupt to the host - first run
 * the host user-entry mitigations (IBRS_ENTER, UNTRAIN_RET,
 * CLEAR_BRANCH_HISTORY). RUN applies IBRS_EXIT and CLEAR_CPU_BUFFERS before
 * returning. The forwarded IRQ keeps entry protection until Linux returns. The host handler is entered with
 * JMP_NOSPEC, and the static call below is a direct jump, so no unprotected
 * indirect branch exists on the forwarding path.
 *
 * Interrupts stay disabled from entry until the final IRETQ or SYSRETQ.
 */
#include <linux/linkage.h>
#include <linux/errno.h>
#include <asm/asm-offsets.h>
#include <asm/percpu.h>
#include <asm/segment.h>
#include <asm/processor-flags.h>
#include <asm/irq_vectors.h>
#include <asm/trapnr.h>
#include <asm/nospec-branch.h>
#include <asm/msr.h>
#include <asm/ibt.h>
#include <asm/smap.h>
#include <gflux/linux/switcher.h>
#include "switcher.h"

#define SW(field) PER_CPU_VAR(gflux_switcher_cpu + field)

/* The application may set these flags; IF is always set, TF, IOPL and VM never. */
#define USER_FLAGS (X86_EFLAGS_CF | X86_EFLAGS_PF | X86_EFLAGS_AF | \
		    X86_EFLAGS_ZF | X86_EFLAGS_SF | X86_EFLAGS_DF | \
		    X86_EFLAGS_OF | X86_EFLAGS_RF | X86_EFLAGS_AC | X86_EFLAGS_ID)

/* The error-code vectors, matching the host's IDT entries. */
#define SW_HAS_ERROR(vector) ((vector == 8) | (vector == 10) | (vector == 11) | \
			      (vector == 12) | (vector == 13) | (vector == 14) | \
			      (vector == 17) | (vector == 21) | (vector == 29) | \
			      (vector == 30))

/*
 * The external module headers do not ship arch/x86/entry/calling.h, so the
 * user entry macros used below live here verbatim from the 6.8 source. The
 * module loader applies their alternatives to module text, as it does for the
 * nospec-branch.h macros.
 */
#ifdef CONFIG_CPU_IBRS_ENTRY
.macro IBRS_ENTER
	ALTERNATIVE "jmp .Lend_\@", "", X86_FEATURE_KERNEL_IBRS
	movl $MSR_IA32_SPEC_CTRL, %ecx
	movq PER_CPU_VAR(x86_spec_ctrl_current), %rdx
	movl %edx, %eax
	shr $32, %rdx
	wrmsr
.Lend_\@:
.endm

.macro IBRS_EXIT
	ALTERNATIVE "jmp .Lend_\@", "", X86_FEATURE_KERNEL_IBRS
	movl $MSR_IA32_SPEC_CTRL, %ecx
	movq PER_CPU_VAR(x86_spec_ctrl_current), %rdx
	movl %edx, %eax
	andl $(~SPEC_CTRL_IBRS), %eax
	shr $32, %rdx
	wrmsr
.Lend_\@:
.endm
#else
.macro IBRS_ENTER
.endm
.macro IBRS_EXIT
.endm
#endif

/*
 * Mitigate Spectre v1 for the conditional swapgs paths: a user entry may
 * speculatively skip the swapgs and a kernel entry may speculatively perform
 * one.
 */
.macro FENCE_SWAPGS_USER_ENTRY
	ALTERNATIVE "", "lfence", X86_FEATURE_FENCE_SWAPGS_USER
.endm

/* The same entry and exit work entry_SYSCALL_64 does around its handler. */
.macro SWITCHER_MITIGATION_ENTER
	IBRS_ENTER
	UNTRAIN_RET
	CLEAR_BRANCH_HISTORY
.endm

.macro SWITCHER_MITIGATION_EXIT
	IBRS_EXIT
	CLEAR_CPU_BUFFERS
.endm

/*
 * Sign-extend an address from the CPU's virtual address width, %cl = 64 minus
 * that width: WRGSBASE and SYSRET fault in ring 0 otherwise.
 */
.macro CANONICAL reg
	shlq %cl, \reg
	sarq %cl, \reg
.endm

/* Host addresses must not reach ring 3: clear what the switcher used. */
.macro CLEAR_SCRATCH
	xorl %eax, %eax
	xorl %ebx, %ebx
	xorl %edx, %edx
	xorl %r12d, %r12d
.endm

/* Push the application registers below ax, matching struct gflux_user_frame. */
.macro PUSH_USER_REST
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

/*
 * Return to the host page table. The FS base stays the application's: the
 * guest kernel runs with it loaded. In: kernel GS. Out: %ecx = CANONICAL
 * shift. Clobbers %rax. Inlined into every direct switch path: no RET may run
 * in ring 0 there.
 */
.macro SWITCHER_LEAVE_APP
	movq SW(SW_HOST_CR3), %rax
	movq %rax, %cr3
	movb $0, SW(SW_IN_APP)
	movzbl gflux_switcher_va_shift(%rip), %ecx
.endm

/*
 * Swap to the user GS and replace the application's base with the guest
 * kernel's, ready for SYSRET without another SWAPGS. No per-CPU access may
 * follow. NMI and #MC entries load the kernel GS base themselves (FSGSBASE).
 */
.macro SWITCHER_GS_TO_GUEST
	swapgs
	rdgsbase %rax
	movq %rax, ST_GSBASE(%rbx)
	movq ST_KERNEL_GSBASE(%rbx), %rax
	CANONICAL %rax
	wrgsbase %rax
.endm

/*
 * Application IDT stubs. The switcher IDT is only mapped by an application page
 * table. A ring 3 event there comes from the application. A ring 0 event comes
 * from host code that runs while the application root is loaded: NMI handlers
 * that read the application stack (perf callchains) or hit WARN, and int3 text
 * patching. It goes unchanged to the host's own gate through the stub's direct
 * jump; treating it as an application event would never return to the
 * interrupted handler. NMI/#DB/#MC/#DF keep their host gates.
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
	/* Each host IRQ has a direct tail jump. Its landing pad clears the
	 * module address used for JMP_NOSPEC before Linux saves pt_regs.
	 */
	.fill SW_IRQ_LANDING - (. - gflux_stub_\@), 1, 0x90
	.type gflux_irq_landing_\@, @notype
gflux_irq_landing_\@:
	UNWIND_HINT_IRET_REGS
	ENDBR
	xorl %eax, %eax
	swapgs
	.fill SW_IRQ_TRAMP - (. - gflux_stub_\@), 1, 0x90
	.size gflux_irq_landing_\@, . - gflux_irq_landing_\@
	.else
	.fill SW_IRQ_TRAMP - (. - gflux_stub_\@), 1, 0x90
	.endif
	/*
	 * The direct jump to this vector's host gate, patched at load as a
	 * static call site. Ring 0 events take it with the hardware frame
	 * unchanged; host IRQs reach it through the landing pad.
	 */
	.type gflux_host_gate_\@, @notype
gflux_host_gate_\@:
.Lgate_\@:
	UNWIND_HINT_IRET_REGS offset=sw_frame
	.byte 0xe9
	.long gflux_uninstalled_gate - (. + 4)
	.fill SW_STUB_SIZE - (. - gflux_stub_\@), 1, 0x90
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
	pushq $0			/* irq_vector */
	pushq %rax			/* orig_ax */
	pushq %rax			/* ax */
	PUSH_USER_REST
	movq SW(SW_STATE), %rbx
	movq $SW_EXIT_SYSCALL, ST_EXIT(%rbx)
	SWITCHER_LEAVE_APP
	SWITCHER_GS_TO_GUEST
	jmp gflux_switcher_to_kernel

.Lrun:
	cmpq $0, SW(SW_USER_CR3)
	je .Lno_app
	movq SW(SW_STATE), %rbx
	movl ST_PUBLISH_COUNT(%rbx), %edi
	testl %edi, %edi
	jz .Lrun_enter
	/*
	 * Consuming the publish batch runs C, so take the host user-entry
	 * mitigations on the host task's idle kernel stack and leave them before
	 * the application starts.
	 */
	movq PER_CPU_VAR(pcpu_hot + X86_top_of_stack), %rsp
	UNWIND_HINT_END_OF_STACK
	SWITCHER_MITIGATION_ENTER
	call gflux_switcher_publish
	SWITCHER_MITIGATION_EXIT
	/* Do not expose the C ABI's scratch registers on a guest exit. */
	xorl %edi, %edi
	xorl %esi, %esi
	xorl %r8d, %r8d
	xorl %r9d, %r9d
	xorl %r10d, %r10d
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

	movq %cr3, %rax
	/* Linux normally assigns user mms a nonzero PCID (kern_pcid).
	 * If both roots use zero, both CR3 loads must invalidate it.
	 */
	testl $0xfff, %eax
	jz .Lshared_pcid
	orq gflux_switcher_noflush(%rip), %rax
	movq %rax, SW(SW_HOST_CR3)
	movq SW(SW_USER_CR3), %rax
	cmpb $0, SW(SW_FLUSH)
	jne 1f
	orq gflux_switcher_noflush(%rip), %rax
	jmp 1f
.Lshared_pcid:
	movq %rax, SW(SW_HOST_CR3)
	movq SW(SW_USER_CR3), %rax
1:	movb $0, SW(SW_FLUSH)
	movq %rax, %cr3
	movb $1, SW(SW_IN_APP)
	/*
	 * Last per-CPU access. Swap to the user GS (the guest kernel's base,
	 * saved in the state page) and replace it with the application's.
	 */
	swapgs
	wrgsbase %rsi

	/*
	 * SYSRET is cheaper than IRET when it restores the same state: RCX and
	 * R11 hold RIP and RFLAGS, as after the application's own SYSCALL.
	 */
	movq ST_FLAGS(%rbx), %rax
	andq $USER_FLAGS, %rax
	orq $(X86_EFLAGS_IF | X86_EFLAGS_FIXED), %rax
	cmpq ST_CX(%rbx), %r8
	jne .Liret_app
	cmpq ST_R11(%rbx), %rax
	jne .Liret_app
	testq $X86_EFLAGS_RF, %rax
	jnz .Liret_app
	movq %rax, %r11
	movq %r8, %rcx
	movq %rbx, %rax
	movq 0*8(%rax), %r15
	movq 1*8(%rax), %r14
	movq 2*8(%rax), %r13
	movq 3*8(%rax), %r12
	movq 4*8(%rax), %rbp
	movq 5*8(%rax), %rbx
	movq 7*8(%rax), %r10
	movq 9*8(%rax), %r8
	movq 11*8(%rax), %rdx
	movq 12*8(%rax), %rsi
	movq 13*8(%rax), %rdi
	movq %r9, %rsp
	movq 8*8(%rax), %r9
	movq 14*8(%rax), %rax
	sysretq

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

	/* IRET would fault in ring 0; report what the CPU reports. */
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
 * interrupt), hardware frame. The stub sent ring 0 events to the host gate, so
 * this is a ring 3 event of the application. Exceptions return to the guest kernel; interrupts stop the
 * application and enter the host handler as if it had interrupted the guest
 * kernel at its exit point.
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
	pushq $0			/* irq_vector */
	pushq $-1			/* orig_ax */
	pushq SW(SW_SCRATCH)		/* ax */
	PUSH_USER_REST
	movq SW(SW_STATE), %rbx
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
	/* Ring 0 work below uses the host user-entry mitigations. */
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
 * App IDT stubs. gflux_switcher_aspace_init() maps this page only in
 * application page tables; the gate offsets are built in switcher.c.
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
 * Resume the guest kernel at its exit point. In: %rbx = state page.
 * gflux_switcher_resume_kernel is entered with the switcher GS and the guest
 * kernel's base in the user GS slot; gflux_switcher_to_kernel with the guest
 * kernel's base already loaded. SYSRET to a non-canonical RIP faults in ring
 * 0, so the entry point is made canonical first.
 */
SYM_CODE_START_LOCAL(gflux_switcher_resume_kernel)
	UNWIND_HINT_UNDEFINED
	swapgs
SYM_INNER_LABEL(gflux_switcher_to_kernel, SYM_L_LOCAL)
	UNWIND_HINT_UNDEFINED
	movq ST_KERNEL_ENTRY(%rbx), %rax
	movzbl gflux_switcher_va_shift(%rip), %ecx
	CANONICAL %rax
	movq %rax, %rcx
	movq $(X86_EFLAGS_IF | X86_EFLAGS_FIXED), %r11
	movq ST_KERNEL_SP(%rbx), %rsp
	CLEAR_SCRATCH
	sysretq
SYM_CODE_END(gflux_switcher_resume_kernel)
