/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Switcher entry for the ring2 model: the application runs at CPL3 and the
 * guest kernel at CPL2 on one page-table root. Only transitions between
 * guest and host, or switches between application roots, change CR3.
 *
 *  - SYSCALL from the application (in_app set) saves its frame and returns
 *    directly to the guest kernel with IRETQ to CPL2. Both contexts run
 *    with IF set. Guest interrupt masking is a software property.
 *  - SYSCALL from the guest kernel (in_app clear) is a host call. The guest
 *    return context is saved in its guest CPU and the host SYSCALL entry is
 *    entered through a CPL3 trampoline page of the host process; the
 *    trampoline's SYSCALL returns here and the guest resumes at CPL2.
 *  - Exception or interrupt from the application: the frame goes to the state
 *    page. IRQs enter Linux on the host root and return through the same
 *    trampoline as a host call, even if they interrupted the guest kernel.
 *  - Guest kernel exceptions retry a first touch or enter the guest
 *    exception table handler on an independent frame.
 *  - Ring 0 events under the application root go to the host gate unchanged.
 *
 * The stubs keep the ring3 layout (SW_STUB_SIZE, SW_IRQ_LANDING, SW_IRQ_TRAMP)
 * so that switcher.c builds one IDT for either entry.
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
#include <gflux/linux/switcher.h>
#include "switcher.h"
#include "entry/asm.h"
#include "roots.h"
#ifdef CONFIG_GFLUX_PKS
#include "shadow/ring2/pks_entry.h"
#else
#include "shadow/ring2/entry.h"
#endif

/* CPL2 with IOPL=0 cannot set IF when it executes IRETQ to CPL3. */
#define R2_GUEST_FLAGS (X86_EFLAGS_FIXED | X86_EFLAGS_IF)

/* The low PCID bits identify a trusted CPU-local slot. The direct
 * switch can run entirely on read-only entry data under the guest root.
 * Recover the selected slot from hardware before touching host state.
 */
.macro ENTER_HOST slot, tmp
	movq	%cr3, \slot
	movq	SW(SW_HOST_CR3), \tmp
	movq	\tmp, %cr3
#ifdef CONFIG_GFLUX_PKS
	/* On the instance root the slot is selected by BIND in memory. */
	testq	$SW_ROOT_COUNT, \slot
	jz	.Lfrom_app_\@
	movq	SW(SW_ACTIVE), \slot
	jmp	.Lhost_ready_\@
.Lfrom_app_\@:
#endif
	andq	$(SW_ROOT_COUNT - 1), \slot
	shlq	$SW_ROOT_SHIFT, \slot
	addq	SW(SW_SELF), \slot
	addq	$SW_ROOTS, \slot
	movq	\slot, SW(SW_ACTIVE)
#ifdef CONFIG_GFLUX_PKS
.Lhost_ready_\@:
#endif
.endm

.macro LOAD_GUEST_CR3
	movq	SW(SW_ACTIVE), %rcx
	movq	ROOT_CR3(%rcx), %rax
	cmpq	$0, SW(SW_RETAIN)
	je	.Lload_\@
	btsq	$63, ROOT_CR3(%rcx)
.Lload_\@:
	movq	%rax, %cr3
.endm

.macro SAVE_CALL
	movq	SW(SW_VCPU), %rsp
	movq	%rcx, VCPU_CALL_IP(%rsp)
	movq	%r11, VCPU_CALL_FLAGS(%rsp)
	movq	SW(SW_SCRATCH), %r11
	movq	%r11, VCPU_CALL_SP(%rsp)
.endm

.macro COPY_TRAP
	movq	%rsp, %rsi
	movq	SW(SW_SELF), %rdi
	addq	$(SW_SCRATCH + 64), %rdi
	movq	%rdi, %rsp
	movl	$TRAP_WORDS, %ecx
	cld
	rep movsq
.endm

/*
 * Application IDT stubs. The hardware frame's CS RPL selects the path:
 * 3 is the application, 2 the guest kernel, 0 is ring 0 under this root.
 */
.macro SWITCHER_STUB vector
	.if \vector < 32 && SW_HAS_ERROR(\vector)
	sw_frame = 8
	.else
	sw_frame = 0
	.endif
	.type gflux_stub_\@, @function
gflux_stub_\@:
	ENDBR
	.if \vector == X86_TRAP_NMI || \vector == X86_TRAP_MC || \vector == X86_TRAP_DB || \vector == X86_TRAP_DF
	SWITCHER_IST \vector, .Lgate_\@
	.else
	testb $1, sw_frame+8(%rsp)
	jnz .Lapp_\@
	testb $2, sw_frame+8(%rsp)
	jnz .Lguest_\@
	jmp .Lgate_\@
.Lapp_\@:
	.if sw_frame == 0
	pushq $0
	.endif
	pushq $\vector
	jmp gflux_ring2_app_trap
.Lguest_\@:
	.if sw_frame == 0
	pushq $0
	.endif
	pushq $\vector
	jmp gflux_ring2_guest_trap
	.endif
	.size gflux_stub_\@, . - gflux_stub_\@
	.if \vector >= 32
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
	.type gflux_host_gate_\@, @notype
gflux_host_gate_\@:
.Lgate_\@:
	UNWIND_HINT_IRET_REGS offset=sw_frame
	.byte 0xe9
	.long gflux_uninstalled_gate - (. + 4)
	.fill SW_STUB_SIZE - (. - gflux_stub_\@), 1, 0x90
	.size gflux_host_gate_\@, . - gflux_host_gate_\@
.endm
	.pushsection .text.gflux_entry, "ax"
	.balign 4096, 0xcc
	.globl gflux_entry_start
gflux_entry_start:
SYM_CODE_START_LOCAL(gflux_ring2_ist_return)
	UNWIND_HINT_UNDEFINED
	popq	%rax
	RESTORE_IST
	popq	%rax
	iretq
SYM_CODE_END(gflux_ring2_ist_return)

SYM_CODE_START(gflux_switcher_syscall)
	UNWIND_HINT_ENTRY
	ENDBR
	swapgs
	FENCE_SWAPGS_USER_ENTRY
	/* Preserve the syscall number and all six arguments during dispatch. */
	movq	%rsp, SW(SW_SCRATCH)
	/* Linux can deliver a signal on the trampoline, even on the way
	 * back from an application IRQ. Dispatch by root before in_app.
	 */
	movq	%cr3, %rsp
	orq	SW(SW_RETAIN), %rsp
	cmpq	SW(SW_HOST_CR3), %rsp
	je	.Lon_host
	movq	SW(SW_STATE), %rsp
	cmpq	$0, ST_IN_APP(%rsp)
	jne	.Lapp_syscall
	cmpq	$GFLUX_HYPERCALL_BIND, %rax
	je	.Lbind
#ifdef CONFIG_GFLUX_PKS
	cmpq	$GFLUX_HYPERCALL_REVOKE, %rax
	je	gflux_pks_revoke_entry
#endif
	cmpq	$GFLUX_HYPERCALL_RUN, %rax
	jne	.Lhostcall
#ifdef CONFIG_GFLUX_PKS
	/* An empty RUN only needs to select the application. */
	cmpl	$0, ST_PUBLISH_COUNT(%rsp)
	jne	.Lopen
	movq	%rsp, %rbx
	jmp	.Lready
.Lopen:
	SET_PKRS 0
	jmp	.Lpublish
#else
	ENTER_HOST %rax, %rsp
	jmp	.Lrun
#endif

.Lbind:
	FIND_ROOT .Lbind_miss
#ifdef CONFIG_GFLUX_PKS
	PKS_BIND
#endif
	movq	ROOT_CR3(%r8), %rax
	xorl	%r8d, %r8d
	movq	%rax, %cr3
.Lbound:
	movq	SW(SW_SCRATCH), %rdx
	xorl	%eax, %eax
	jmp	.Lreturn_cpl2
.Lbind_miss:
	movl	$__NR_ioctl, %eax
	jmp	.Lhostcall

.Lon_host:
	cmpq	$GFLUX_HYPERCALL_RUN, %rax
	je	.Lrun
	cmpq	$GFLUX_HYPERCALL_KERNEL_RET, %rax
	je	.Lhost_return
	movq	SW(SW_SCRATCH), %rsp
	swapgs
	jmp	__SCT__gflux_host_syscall

.Lrun:
#ifdef CONFIG_GFLUX_PKS
	/* Bootstrap starts on the host mm. Later calls can publish on
	 * either runtime root because fast GUP walks current->mm explicitly.
	 */
	LOAD_GUEST_CR3
.Lpublish:
#endif
	movq	SW(SW_STATE), %rbx
	movl	ST_PUBLISH_COUNT(%rbx), %edi
	testl	%edi, %edi
	jz	1f
	movq	PER_CPU_VAR(pcpu_hot + X86_top_of_stack), %rsp
	UNWIND_HINT_END_OF_STACK
	/* Keep the host task's pt_regs as the last userspace frame. */
	subq	$PTREGS_SIZE, %rsp
	ENCODE_FRAME_POINTER
	SWITCHER_MITIGATION_ENTER
	call	gflux_switcher_publish
	SWITCHER_MITIGATION_EXIT
	xorl	%ebp, %ebp
1:	UNWIND_HINT_UNDEFINED
#ifdef CONFIG_GFLUX_PKS
	SET_PKRS GFLUX_PKRS_GUEST
.Lready:
	UNWIND_HINT_UNDEFINED
#else
	LOAD_GUEST_CR3
#endif
	cmpq	$0, ST_PENDING(%rbx)
	jne	.Lpending
	movq	$1, ST_IN_APP(%rbx)
	/* The guest may rewrite the state page meanwhile; read each value once. */
	movzbl	SW(SW_VA_SHIFT), %ecx
	movq	ST_IP(%rbx), %r8
	movq	%r8, %rdx
	CANONICAL %rdx
	cmpq	%r8, %rdx
	jne	.Lrun_bad_ip
	movq	ST_SP(%rbx), %r9
	movq	%r9, %rdx
	CANONICAL %rdx
	cmpq	%r9, %rdx
	jne	.Lrun_bad_sp
	movq	ST_GSBASE(%rbx), %rsi
	CANONICAL %rsi
	movq	SW(SW_SELF), %rdi
	movq	ST_FLAGS(%rbx), %rax
	andq	$USER_FLAGS, %rax
	orq	$(X86_EFLAGS_IF | X86_EFLAGS_FIXED), %rax
#ifdef CONFIG_GFLUX_PKS
	PKS_SELECT_APP
#endif
	/* Last per-CPU access: restore the guest GS, then load the app's. */
	swapgs
	wrgsbase %rsi
#ifdef CONFIG_GFLUX_PKS
	SYSRET_APP .Liret_app
.Liret_app:
#endif
	leaq	SW_IRET_END(%rdi), %rsp
	pushq	$__USER_DS
	pushq	%r9
	pushq	%rax
	pushq	$__USER_CS
	pushq	%r8
	movq	%rbx, %rax
	movq	0*8(%rax), %r15
	movq	1*8(%rax), %r14
	movq	2*8(%rax), %r13
	movq	3*8(%rax), %r12
	movq	4*8(%rax), %rbp
	movq	5*8(%rax), %rbx
	movq	6*8(%rax), %r11
	movq	7*8(%rax), %r10
	movq	8*8(%rax), %r9
	movq	9*8(%rax), %r8
	movq	10*8(%rax), %rcx
	movq	11*8(%rax), %rdx
	movq	12*8(%rax), %rsi
	movq	13*8(%rax), %rdi
	movq	14*8(%rax), %rax
	iretq

	/* IRET would fault in ring 0; report what the CPU would report. */
.Lrun_bad_sp:
	movq	$12, ST_VECTOR(%rbx)
	jmp	.Lrun_bad
.Lrun_bad_ip:
	movq	$13, ST_VECTOR(%rbx)
.Lrun_bad:
	movq	$SW_EXIT_EXCEPTION, ST_EXIT(%rbx)
	movq	$0, ST_ERROR(%rbx)
	movq	$0, ST_ADDRESS(%rbx)
	jmp	.Lresume_guest
.Lpending:
	movq	$SW_EXIT_EVENT, ST_EXIT(%rbx)
.Lresume_guest:
	/* The application frame already contains its GS base. An IRQ may
	 * have interrupted the guest on either side of WRGSBASE.
	 */
	movq	SW(SW_SELF), %rdi
	movzbl	SW(SW_VA_SHIFT), %ecx
	movq	ST_KERNEL_GSBASE(%rbx), %rax
	CANONICAL %rax
	swapgs
	wrgsbase %rax
	jmp	gflux_ring2_to_guest

.Lapp_syscall:
	addq	$ST_FRAME_TOP, %rsp
	pushq	SW(SW_SCRATCH)		/* sp */
	pushq	%r11			/* flags */
	pushq	%rcx			/* ip */
	pushq	$0			/* irq_vector */
	pushq	%rax			/* orig_ax */
	pushq	%rax			/* ax */
	PUSH_USER_REST
	movq	SW(SW_STATE), %rbx
	movq	$SW_EXIT_SYSCALL, ST_EXIT(%rbx)
	movq	SW(SW_SELF), %rdi
	movzbl	SW(SW_VA_SHIFT), %ecx
	SWITCHER_GS_TO_GUEST
	jmp	gflux_ring2_to_guest

/*
 * Linux preserves the callee-saved registers through the trampoline. Only
 * the guest's SYSCALL return frame must follow the vCPU if the call sleeps.
 */
.Lhostcall:
	cmpq	$GFLUX_HYPERCALL_LEAVE, %rax
	je	.Lleave
	ENTER_CALL
	/* These calls transfer data without editing either root. A notifier
	 * or a migration still invalidates the PCID during the call.
	 */
	cmpq	$__NR_preadv, %rax
	je	.Lhost_enter
	cmpq	$__NR_pwritev2, %rax
	je	.Lhost_enter
	cmpq	$__NR_pread64, %rax
	je	.Lhost_enter
	cmpq	$__NR_pwrite64, %rax
	je	.Lhost_enter
	cmpq	$__NR_statx, %rax
	je	.Lhost_enter
	/* Creation and timer programming leave the current root alone.
	 * BIND loads a fresh slot on a miss. Destruction and PTE revokes
	 * invalidate precisely the affected slots, including dormant ones.
	 */
	cmpq	$__NR_ioctl, %rax
	jne	.Lhost_flush
#ifdef CONFIG_GFLUX_PKS
	/* Memory management can bind, invalidate or destroy the app.
	 * Resume the shared kernel before committing the next user root.
	 */
	movq	SW(SW_STATE), %rsp
	movl	$1, ST_SWITCH_ROOT(%rsp)
#endif
	cmpl	$SW_PTE_BATCH, %esi
	je	.Lhost_enter
	cmpl	$SW_ASPACE_CREATE, %esi
	je	.Lhost_enter
	cmpl	$SW_ASPACE_DESTROY, %esi
	je	.Lhost_enter
	cmpl	$SW_ASPACE_BIND, %esi
	je	.Lhost_enter
	cmpl	$SW_TIMER, %esi
	je	.Lhost_enter
.Lhost_flush:
	btrq	$63, ROOT_CR3(%r11)
.Lhost_enter:
	movq	SW(SW_TRAMP_SP), %rsp
	movq	SW(SW_TRAMP), %rcx
	movq	$(X86_EFLAGS_IF | X86_EFLAGS_FIXED), %r11
	swapgs
	jmp	__SCT__gflux_host_syscall

.Lhost_return:
	/* ASPACE_BIND or migration may have changed the active guest root. */
	movq	SW(SW_VCPU), %rsp
	cmpq	$0, VCPU_IRQ_VECTOR(%rsp)
	je	1f
	movq	$0, VCPU_IRQ_VECTOR(%rsp)
	addq	$VCPU_IRQ, %rsp
	jmp	gflux_ring2_restore_trap
1:	movq	VCPU_CALL_SP(%rsp), %rdx
	movq	VCPU_CALL_IP(%rsp), %rdi
	movq	VCPU_CALL_FLAGS(%rsp), %r11
	/* A bind, migration or shootdown has already cleared NOFLUSH on
	 * the affected slots. Ordinary I/O leaves the guest mappings intact.
	 */
#ifdef CONFIG_GFLUX_PKS
	movq	%rdx, %rsi
	PKS_RESUME_KERNEL
	SET_PKRS GFLUX_PKRS_GUEST
	movq	%rsi, %rdx
#else
	LOAD_GUEST_CR3
#endif
	movq	%rdi, %rcx
	movq	%r10, %rax
.Lreturn_cpl2:
	movq	SW(SW_SELF), %rsp
	leaq	SW_IRET_END(%rsp), %rsp
	swapgs
	pushq	$GFLUX_RING2_DS
	pushq	%rdx
	andq	$USER_FLAGS, %r11
	orq	$R2_GUEST_FLAGS, %r11
	pushq	%r11
	pushq	$GFLUX_RING2_CS
	pushq	%rcx
	iretq

.Lleave:
	/* The guest image and stack are mapped at the same VA in the host mm.
	 * Shutdown continues there even after close tears down the guest root.
	 */
	LEAVE_ROOT
	movq	$(X86_EFLAGS_IF | X86_EFLAGS_FIXED), %r11
	xorl	%eax, %eax
	swapgs
	sysretq
SYM_CODE_END(gflux_switcher_syscall)

/*
 * Return to the guest kernel at its exit point. In: %rbx = state page,
 * %rdi = host CPU switcher, %gs = the guest's GS base. The state page is
 * written by the guest; a non-canonical entry point faults in ring 0.
 */
SYM_CODE_START_LOCAL(gflux_ring2_to_guest)
	UNWIND_HINT_UNDEFINED
#ifdef CONFIG_GFLUX_PKS
	PKS_ENTER_KERNEL
#endif
	movq	$0, ST_IN_APP(%rbx)
	leaq	SW_IRET_END(%rdi), %rsp
	movq	ST_KERNEL_SP(%rbx), %rdx
	pushq	$GFLUX_RING2_DS
	pushq	%rdx
	pushq	$R2_GUEST_FLAGS
	pushq	$GFLUX_RING2_CS
	movq	ST_KERNEL_ENTRY(%rbx), %rax
	movzbl	SW_VA_SHIFT(%rdi), %ecx
	CANONICAL %rax
	pushq	%rax
	CLEAR_SCRATCH
	iretq
SYM_CODE_END(gflux_ring2_to_guest)

/*
 * Application exception or external interrupt. Stack: vector, error (0 for an
 * interrupt), hardware frame. Exceptions return to the guest kernel; an
 * interrupt stops the application and enters the host handler, whose return
 * frame resumes the guest at CPL2.
 */
SYM_CODE_START_LOCAL(gflux_ring2_app_trap)
	UNWIND_HINT_UNDEFINED
	swapgs
	FENCE_SWAPGS_USER_ENTRY
	ASM_CLAC
	movq	%rax, SW(SW_SCRATCH)
	movq	%rsp, %rax
	movq	SW(SW_STATE), %rsp
	addq	$ST_FRAME_TOP, %rsp
	pushq	5*8(%rax)		/* sp */
	pushq	4*8(%rax)		/* flags */
	pushq	2*8(%rax)		/* ip */
	pushq	$0			/* irq_vector */
	pushq	$-1			/* orig_ax */
	pushq	SW(SW_SCRATCH)		/* ax */
	PUSH_USER_REST
	movq	SW(SW_STATE), %rbx
	movq	%rax, %r12
	movq	0*8(%r12), %rcx
	cmpq	$32, %rcx
	jae	.Ltrap_host
	movq	%rcx, ST_VECTOR(%rbx)
	movq	1*8(%r12), %rax
	movq	%rax, ST_ERROR(%rbx)
	xorl	%eax, %eax
	cmpq	$X86_TRAP_PF, %rcx
	jne	1f
	movq	%cr2, %rax
1:	movq	%rax, ST_ADDRESS(%rbx)
	movq	$SW_EXIT_EXCEPTION, ST_EXIT(%rbx)
	movq	SW(SW_SELF), %rdi
	movzbl	SW(SW_VA_SHIFT), %ecx
	SWITCHER_GS_TO_GUEST
	jmp	gflux_ring2_to_guest

.Ltrap_host:
	movq	$0, ST_IN_APP(%rbx)
	movq	$SW_EXIT_EVENT, ST_EXIT(%rbx)
	movq	SW(SW_SELF), %rdi
	movzbl	SW(SW_VA_SHIFT), %ecx
	SWITCHER_GS_TO_GUEST
	swapgs
	ENTER_TRAP %r12, 7
	movzbl	SW(SW_VA_SHIFT), %ecx
	btrq	$63, ROOT_CR3(%rax)
	/* Resume at the guest event dispatcher after the host handles the IRQ. */
	movq	SW(SW_VCPU), %rdi
	movq	ST_KERNEL_ENTRY(%rbx), %rax
	CANONICAL %rax
	movq	%rax, VCPU_CALL_IP(%rdi)
	movq	ST_KERNEL_SP(%rbx), %rax
	CANONICAL %rax
	movq	%rax, VCPU_CALL_SP(%rdi)
	movq	$R2_GUEST_FLAGS, VCPU_CALL_FLAGS(%rdi)
	movq	%r12, %rsp
	jmp	gflux_ring2_forward_irq
SYM_CODE_END(gflux_ring2_app_trap)

/*
 * Exception from the guest kernel at CPL2. The hardware frame sits on the
 * hardware entry stack (TSS.RSP0). Save the registers below it, let C install a
 * supervisor mapping for a first touch, then either retry the instruction or
 * report an unhandled fault.
 */
SYM_CODE_START_LOCAL(gflux_ring2_guest_trap)
	UNWIND_HINT_UNDEFINED
	swapgs
	FENCE_SWAPGS_USER_ENTRY
	ASM_CLAC
	pushq	%rax
	PUSH_USER_REST
	movq	%rsp, %r13
	ENTER_TRAP %r13, TRAP_WORDS
	cld
	cmpq	$32, TRAP_GPRS*8(%r13)
	jb	1f
	/* Linux may schedule another task on this CPU during IRQ exit. */
	movq	SW(SW_VCPU), %rdi
	addq	$VCPU_IRQ, %rdi
	movq	%r13, %rsi
	movl	$TRAP_WORDS, %ecx
	rep movsq
	leaq	TRAP_GPRS*8(%r13), %rsp
	xorl	%r13d, %r13d
	xorl	%esi, %esi
	jmp	gflux_ring2_forward_irq
1:	xorl	%r12d, %r12d
	cmpq	$X86_TRAP_PF, TRAP_GPRS*8(%r13)
	jne	1f
	movq	%cr2, %r12
1:
	/* Move off the CPU entry stack before the fault handler can sleep. */
	movq	PER_CPU_VAR(pcpu_hot + X86_top_of_stack), %rsp
	/* The guest BP belongs to a different stack. Preserve the host
	 * register frame for the Linux frame-pointer unwinder.
	 */
	subq	$PTREGS_SIZE, %rsp
	ENCODE_FRAME_POINTER
	subq	$TRAP_WORDS*8, %rsp
	movq	%rsp, %rdi
	movq	%r13, %rsi
	movl	$TRAP_WORDS, %ecx
	rep movsq
	SWITCHER_MITIGATION_ENTER
	movq	SW(SW_VCPU), %rdi
	movq	%rsp, %rsi
	movq	%r12, %rdx
	call	gflux_ring2_guest_trap_handler
	testb	%al, %al
	jz	.Lguest_bad
	SWITCHER_MITIGATION_EXIT
	jmp	gflux_ring2_restore_trap

.Lguest_bad:
	/* A fatal guest exception terminates its host process. Linux sees
	 * the original user IP/SP and performs normal exit_group teardown.
	 */
	SWITCHER_MITIGATION_EXIT
	movq	17*8(%rsp), %rcx
	movq	20*8(%rsp), %rsp
	movq	$(X86_EFLAGS_IF | X86_EFLAGS_FIXED), %r11
	movl	$__NR_exit_group, %eax
	movl	$1, %edi
	swapgs
	jmp	__SCT__gflux_host_syscall
SYM_CODE_END(gflux_ring2_guest_trap)

/* Both a repaired fault and an interrupted CPL2 context have this frame. */
SYM_CODE_START_LOCAL(gflux_ring2_restore_trap)
	UNWIND_HINT_UNDEFINED
	RESUME_TRAP
	/* An event arriving after the final guest check must be dispatched
	 * before IRET. Only the application return has a complete saved frame.
	 */
	movq	SW(SW_STATE), %rbx
	cmpq	$0, ST_IN_APP(%rbx)
	je	1f
	cmpq	$0, ST_PENDING(%rbx)
	jne	.Lpending
1:	popq	%r15
	popq	%r14
	popq	%r13
	popq	%r12
	popq	%rbp
	popq	%rbx
	popq	%r11
	popq	%r10
	popq	%r9
	popq	%r8
	popq	%rcx
	popq	%rdx
	popq	%rsi
	popq	%rdi
	popq	%rax
	swapgs
	/* Drop the vector and the error code the stub pushed. */
	addq	$16, %rsp
	iretq
SYM_CODE_END(gflux_ring2_restore_trap)

/* Input: kernel GS and an entry stack beginning with vector and error.
 * Linux must see a normal CPL3 return on its own mm, including on migration.
 */
SYM_CODE_START_LOCAL(gflux_ring2_forward_irq)
	UNWIND_HINT_UNDEFINED
	SWITCHER_MITIGATION_ENTER
	movq	SW(SW_TRAMP), %rax
	movq	%rax, 2*8(%rsp)
	movq	$__USER_CS, 3*8(%rsp)
	movq	$(X86_EFLAGS_IF | X86_EFLAGS_FIXED), 4*8(%rsp)
	movq	SW(SW_TRAMP_SP), %rax
	movq	%rax, 5*8(%rsp)
	movq	$__USER_DS, 6*8(%rsp)
	popq	%rcx
	addq	$8, %rsp
	xorl	%edi, %edi
	CLEAR_SCRATCH
	imulq	$SW_STUB_SIZE, %rcx, %rax
	leaq	gflux_switcher_stubs+SW_IRQ_LANDING(%rax), %rax
	JMP_NOSPEC rax
SYM_CODE_END(gflux_ring2_forward_irq)

#ifdef CONFIG_GFLUX_PKS
	PKS_SERVICE_ENTRY
#endif
	.balign 4096, 0xcc
	.globl gflux_entry_end
gflux_entry_end:
	.popsection
	.pushsection .text.stubs, "ax"
	.balign 4096, 0xcc
SYM_CODE_START(gflux_switcher_stubs)
	UNWIND_HINT_UNDEFINED
	vector = 0
	.rept 256
	SWITCHER_STUB vector
	vector = vector + 1
	.endr
SYM_CODE_END(gflux_switcher_stubs)
	.globl gflux_stubs_end
gflux_stubs_end:
SYM_CODE_START_LOCAL(gflux_uninstalled_gate)
	UNWIND_HINT_UNDEFINED
	ud2
SYM_CODE_END(gflux_uninstalled_gate)
	.popsection
