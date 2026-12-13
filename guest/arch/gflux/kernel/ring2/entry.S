/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Guest return to the application: restore its frame from the state page and
 * IRETQ from CPL2 to CPL3, without a CR3 write or a trip through CPL0.
 */

#include <linux/linkage.h>
#include <asm/asm-offsets.h>
#include <asm/page.h>
#include <asm/thread_info.h>
#include <asm/segment.h>
#include <asm/processor-flags.h>
#include <gflux/linux/switcher.h>
#ifdef CONFIG_GFLUX_DETACH
#include <asm/unistd.h>
#include <gflux/linux/detach.h>
#endif

/* Flags the application may set; IOPL, TF, VM and NT are cleared. */
#define GFLUX_USER_RFLAGS (X86_EFLAGS_CF | X86_EFLAGS_PF | X86_EFLAGS_AF | \
			   X86_EFLAGS_ZF | X86_EFLAGS_SF | X86_EFLAGS_DF | \
			   X86_EFLAGS_OF | X86_EFLAGS_RF | X86_EFLAGS_AC | \
			   X86_EFLAGS_ID)

.pushsection .init.text, "ax"
/*
 * The first schedule saves the idle task's stack. It must remain accessible
 * on guest_cr3 after RUN, when the host pthread stack is no longer mapped.
 */
SYM_CODE_START(gflux_arch_start_kernel)
	leaq init_stack + THREAD_SIZE - PAGE_SIZE(%rip), %rsp
	xorl %ebp, %ebp
	call start_kernel
SYM_CODE_END(gflux_arch_start_kernel)
.popsection
.pushsection .text, "ax"

#ifdef CONFIG_SMP
SYM_CODE_START(gflux_arch_start_secondary)
	movq %rsi, %rsp
	xorl %ebp, %ebp
	call start_secondary
SYM_CODE_END(gflux_arch_start_secondary)
#endif

/* A vCPU that never ran an application is still on the host mm. */
SYM_FUNC_START(gflux_ring2_leave)
	movl %cs, %eax
	testb $1, %al
	jnz 1f
#ifdef CONFIG_GFLUX_DETACH
	movl gflux_host_dev_fd(%rip), %edi
	movl $GFLUX_DETACH_LEAVE, %esi
	xorl %edx, %edx
	movl $__NR_ioctl, %eax
	int $GFLUX_DETACH_GATE
#else
	movl $GFLUX_HYPERCALL_LEAVE, %eax
	syscall
#endif
1:	ret
SYM_FUNC_END(gflux_ring2_leave)

/*
 * Enter the application of the current task. %rdi: this CPU's thread state
 * page, with frame and kernel_sp already set. The guest kernel GS base
 * is the current one; the FS base already is the application's.
 */
SYM_CODE_START(gflux_run_user)
	/* Keep the guest kernel GS base in the state page for the host entry. */
	rdgsbase %rax
	movq %rax, ST_kernel_gsbase(%rdi)
#ifdef CONFIG_GFLUX_DETACH
	/* First RUN attaches the host task. Further RUNs can publish a
	 * batch on its current Linux mm before re-entering the application.
	 */
	movl %cs, %ecx
	testb $1, %cl
	jnz 1f
	cmpl $0, ST_publish_count(%rdi)
	jne 1f
	movl $GFLUX_HYPERCALL_RUN, %eax
	int $GFLUX_DETACH_GATE
	ud2
1:	movl gflux_host_dev_fd(%rip), %edi
	movl $GFLUX_DETACH_RUN, %esi
	xorl %edx, %edx
	movl $__NR_ioctl, %eax
	testb $1, %cl
	jnz 2f
	int $GFLUX_DETACH_GATE
	ud2
2:	syscall
	ud2
#else
	/*
	 * The bootstrap still runs at CPL3 on the host mm: ask the switcher for
	 * the shared guest root. It enters the application from the state page.
	 */
	movl %cs, %eax
	andl $3, %eax
	cmpl $3, %eax
	je .Lrun
	/* Only CPL0 can select the application PCID. A pending PTE batch
	 * uses the same RUN to publish and return in one transition.
	 */
	cmpl $0, ST_switch_root(%rdi)
	jne .Lrun
	cmpl $0, ST_publish_count(%rdi)
	jne .Lrun
	/* An IRQ after this store can use the complete application frame.
	 * Earlier posts are visible to the check here and at RUN.
	 */
	movq $1, ST_in_app(%rdi)
	cmpq $0, ST_pending(%rdi)
	jne .Lpending
	/* Load the application GS base; no %gs access may follow wrgsbase. */
	movq UF_GSBASE(%rdi), %rax
	wrgsbase %rax
	/* Build the IRETQ frame on the guest kernel stack. */
	pushq $__USER_DS
	pushq UF_SP(%rdi)
	/* Low 32 bits only: bit 33 is umode and not part of RFLAGS. */
	movl UF_FLAGS(%rdi), %eax
	andl $GFLUX_USER_RFLAGS, %eax
	orl $(X86_EFLAGS_IF | X86_EFLAGS_FIXED), %eax
	pushq %rax
	pushq $__USER_CS
	pushq UF_IP(%rdi)
#endif
.Lrestore:
	/* Restore the general registers; %rdi holds the frame base until last. */
	movq UF_R15(%rdi), %r15
	movq UF_R14(%rdi), %r14
	movq UF_R13(%rdi), %r13
	movq UF_R12(%rdi), %r12
	movq UF_BP(%rdi), %rbp
	movq UF_BX(%rdi), %rbx
	movq UF_R11(%rdi), %r11
	movq UF_R10(%rdi), %r10
	movq UF_R9(%rdi), %r9
	movq UF_R8(%rdi), %r8
	movq UF_CX(%rdi), %rcx
	movq UF_DX(%rdi), %rdx
	movq UF_SI(%rdi), %rsi
	movq UF_AX(%rdi), %rax
	movq UF_DI(%rdi), %rdi
	iretq
#ifndef CONFIG_GFLUX_DETACH
.Lpending:
	movq $0, ST_in_app(%rdi)
.Lrun:
	movl $GFLUX_HYPERCALL_RUN, %eax
	syscall
	ud2
#endif
SYM_CODE_END(gflux_run_user)

/* Keep a real SYSCALL directly before the landing point. Linux backs up
 * RIP by two bytes when it restarts an interrupted host syscall. */
	.balign 16
	.fill 14, 1, 0x90
	syscall
SYM_CODE_START(gflux_ring2_host_return)
	movq %rax, %r10
	movl $GFLUX_HYPERCALL_KERNEL_RET, %eax
	syscall
	ud2
SYM_CODE_END(gflux_ring2_host_return)

/* Entered on the interrupted task's stack. All registers are already in
 * the independent fault frame. A same-CPL IRETQ restores SS:RSP in long mode. */
SYM_CODE_START(gflux_ring2_exception_entry)
	cld
	andq $-16, %rsp
	call gflux_ring2_fixup
	movq %rax, %rdi
	pushq $GFLUX_RING2_DS
	pushq UF_SP(%rdi)
	pushq UF_FLAGS(%rdi)
	pushq $GFLUX_RING2_CS
	pushq UF_IP(%rdi)
	jmp .Lrestore
SYM_CODE_END(gflux_ring2_exception_entry)
.popsection
