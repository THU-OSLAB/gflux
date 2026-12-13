/* SPDX-License-Identifier: GPL-2.0 */
/* One Linux execution mm. Linux owns CR3, PCID selection and TLB lifetime.
 * CPL3 uses SYSCALL. The DPL2 gate supplies a hardware frame before the
 * switcher restores PKRS and forwards a guest call to the Linux entry.
 */
#include <linux/linkage.h>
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
#include <asm/page_64_types.h>
#include <gflux/linux/switcher.h>
#include <gflux/linux/detach.h>
#include "entry/detach.h"
#include "entry/pks.h"
#include "entry/asm.h"

#define CPU(field) PER_CPU_VAR(gflux_detach_cpu + field)
#define TSS(field) field(%rcx)
#define GUEST_FLAGS (X86_EFLAGS_FIXED | X86_EFLAGS_IF)

.macro PKRS value
	movl $GFLUX_PKRS_MSR, %ecx
	movl $\value, %eax
	xorl %edx, %edx
	wrmsr
.endm

/* SWAPGS selects a trusted entry base. The same store saves SP in
 * Linux per-CPU memory during Linux returns and in K1 during execution.
 * Neither the user GS nor guest-writable memory selects Linux's base.
 */
.macro EXECUTION_GS
	movq CPU(DT_STACK), %rax
	subq $(gflux_detach_cpu + DT_SP - ENTRY_SAVE_SP), %rax
	wrgsbase %rax
.endm

.macro LINUX_GS
	movl $__CPUNODE_SEG, %eax
	lsll %eax, %eax
	andl $VDSO_CPUNODE_MASK, %eax
	movq gflux_cpu_stacks(,%rax,8), %rax
	movq DT_HOST_GS(%rax), %rax
	wrgsbase %rax
.endm

.macro VA_SHIFT
	ALTERNATIVE "movl $16, %ecx", "movl $7, %ecx", X86_FEATURE_LA57
.endm

/* The private TSS mirrors Linux while on the host. Change it with IRQs
 * off. The execution IDT also recognizes a Linux IST during handover.
 */
.macro GUEST_STACKS
	movq CPU(DT_TSS), %rcx
	lidt gflux_execution_idt(%rip)
	movq CPU(DT_STACK), %rax
	addq $ENTRY_RSP0, %rax
	movq %rax, TSS(4)
	.irp i,0,1,2,3
	addq $ENTRY_IST_SIZE, %rax
	movq %rax, TSS(DT_TSS_IST + 8*\i)
	.endr
.endm

.macro HOST_STACKS
	movq CPU(DT_TSS), %rcx
	movq CPU(DT_SP0), %rax
	movq %rax, TSS(4)
	.irp i,0,1,2,3
	movq CPU(DT_IST + 8*\i), %rax
	movq %rax, TSS(DT_TSS_IST + 8*\i)
	.endr
	lidt gflux_linux_idt(%rip)
.endm

/* An IST gate can interrupt SWAPGS or WRMSR. On an execution scratch
 * stack, carry the exact rights through the original Linux IST handler.
 */
.macro SWITCHER_IST vector, gate
	testq %rsp, %rsp
	js \gate
	jmp .List_\@
	.pushsection .text, "ax"
.List_\@:
	UNWIND_HINT_UNDEFINED
	pushq %rax
	pushq %rcx
	pushq %rdx
	movl $GFLUX_PKRS_MSR, %ecx
	rdmsr
	pushq %rax
	xorl %eax, %eax
	wrmsr
	movl $__CPUNODE_SEG, %eax
	lsll %eax, %eax
	andl $VDSO_CPUNODE_MASK, %eax
	movq gflux_cpu_stacks(,%rax,8), %rcx
	movq %rsp, %rdx
	.if \vector == X86_TRAP_DF
	movq DT_IST + 8*IST_INDEX_DF(%rcx), %rsp
	.irp off,72,64,56,48,40,32
	pushq \off(%rdx)
	.endr
	.else
	.if \vector == X86_TRAP_NMI
	movq DT_IST + 8*IST_INDEX_NMI(%rcx), %rsp
	.elseif \vector == X86_TRAP_DB
	movq DT_IST + 8*IST_INDEX_DB(%rcx), %rsp
	.else
	movq DT_IST + 8*IST_INDEX_MCE(%rcx), %rsp
	.endif
	pushq %rdx
	movq %rsp, %rcx
	pushq $__KERNEL_DS
	pushq %rcx
	pushq $X86_EFLAGS_FIXED
	pushq $__KERNEL_CS
	pushq $gflux_detach_ist_return
	.endif
	pushq 24(%rdx)
	movq 16(%rdx), %rcx
	movq 8(%rdx), %rdx
	popq %rax
	jmp \gate
	.popsection
.endm

.text
SYM_CODE_START_LOCAL(gflux_detach_ist_return)
	UNWIND_HINT_UNDEFINED
	popq %rsp
	popq %rax
	movl $GFLUX_PKRS_MSR, %ecx
	xorl %edx, %edx
	wrmsr
	popq %rdx
	popq %rcx
	popq %rax
	iretq
SYM_CODE_END(gflux_detach_ist_return)

/* Called only from CPL2. Keep the Linux syscall register ABI intact. */
SYM_CODE_START_LOCAL(gflux_detach_call)
	UNWIND_HINT_IRET_REGS
	swapgs
	FENCE_SWAPGS_USER_ENTRY
	ASM_CLAC
	cld
	cmpq $GFLUX_HYPERCALL_RUN, %rax
	jne 1f
	movq %rsp, %rbx
	andq $-4096, %rbx
	jmp .Lrun
1:	pushq %rax
	pushq %rdx
	PKRS 0
	LINUX_GS
	HOST_STACKS
	popq %rdx
	popq %rax
	movq CPU(DT_VCPU), %rcx
	movq 0(%rsp), %r11
	movq %r11, VCPU_CALL_IP(%rcx)
	movq 16(%rsp), %r11
	movq %r11, VCPU_CALL_FLAGS(%rcx)
	movq 24(%rsp), %r11
	movq %r11, VCPU_CALL_SP(%rcx)
	movq CPU(DT_STATE), %rcx
	movq ST_HOST_SP(%rcx), %rsp
	movabsq $DT_RESUME, %rcx
	movl $GUEST_FLAGS, %r11d
	swapgs
	jmp __SCT__gflux_host_syscall
SYM_CODE_END(gflux_detach_call)

SYM_CODE_START(gflux_switcher_syscall)
	UNWIND_HINT_ENTRY
	ENDBR
	swapgs
	FENCE_SWAPGS_USER_ENTRY
	movq %rsp, CPU(DT_SP)
	rdgsbase %rsp
	testq %rsp, %rsp
	jns .Lapp_call
	cmpq $0, CPU(DT_STATE)
	je .Lworker
	cmpq $GFLUX_HYPERCALL_KERNEL_RET, %rax
	je .Lreturn
	jmp .Llinux
.Lworker:
	cmpq $GFLUX_HYPERCALL_BIND, %rax
	jne .Llinux
	movl $__NR_ioctl, %eax
.Llinux:
	movq CPU(DT_SP), %rsp
	swapgs
	jmp __SCT__gflux_host_syscall

.Lreturn:
	movq CPU(DT_VCPU), %rsp
	cmpq $0, VCPU_IRQ_VECTOR(%rsp)
	je 1f
	movq $0, VCPU_IRQ_VECTOR(%rsp)
	addq $VCPU_IRQ, %rsp
	jmp gflux_detach_restore
1:	GUEST_STACKS
	cmpq $0, VCPU_CALL_IP(%rsp)
	je .Lhost_run
	/* Linux preserves the callee-saved registers across this call. */
	movq %rsp, %rdi
	movq CPU(DT_STACK), %rsp
	addq $ENTRY_RSP0, %rsp
	pushq $GFLUX_RING2_DS
	pushq VCPU_CALL_SP(%rdi)
	movq VCPU_CALL_FLAGS(%rdi), %r11
	andq $USER_FLAGS, %r11
	orq $GUEST_FLAGS, %r11
	pushq %r11
	pushq $GFLUX_RING2_CS
	pushq VCPU_CALL_IP(%rdi)
	EXECUTION_GS
	PKRS GFLUX_PKRS_GUEST
	movq %r10, %rax
	xorl %edi, %edi
	swapgs
	iretq
.Lhost_run:
	movq CPU(DT_STACK), %rbx
	EXECUTION_GS
	PKRS GFLUX_PKRS_GUEST
.Lrun:
	UNWIND_HINT_UNDEFINED
	cmpq $0, ST_PENDING(%rbx)
	jne .Lpending
	VA_SHIFT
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
	movq ST_FLAGS(%rbx), %rax
	andq $USER_FLAGS, %rax
	orq $GUEST_FLAGS, %rax
	movq $1, ST_IN_APP(%rbx)
	leaq ENTRY_RSP0(%rbx), %rsp
	swapgs
	wrgsbase %rsi
	SYSRET_APP .Liret
.Liret:
	IRET_APP
.Lbad_sp:
	movq $12, ST_VECTOR(%rbx)
	jmp .Lbad
.Lbad_ip:
	movq $13, ST_VECTOR(%rbx)
.Lbad:
	movq $SW_EXIT_EXCEPTION, ST_EXIT(%rbx)
	movq $0, ST_ERROR(%rbx)
	jmp .Lguest_gs
.Lpending:
	movq $SW_EXIT_EVENT, ST_EXIT(%rbx)
.Lguest_gs:
	movq ST_KERNEL_GSBASE(%rbx), %rax
	VA_SHIFT
	CANONICAL %rax
	swapgs
	wrgsbase %rax
	jmp gflux_detach_guest
.Lapp_call:
	addq $(gflux_detach_cpu + DT_SP - ENTRY_SAVE_SP + ST_FRAME_TOP), %rsp
	pushq CPU(DT_SP)
	pushq %r11
	pushq %rcx
	pushq $0
	pushq %rax
	pushq %rax
	PUSH_USER_REST
	movq %rsp, %rbx
	movq $SW_EXIT_SYSCALL, ST_EXIT(%rbx)
	VA_SHIFT
	SWITCHER_GS_TO_GUEST
	jmp gflux_detach_guest
SYM_CODE_END(gflux_switcher_syscall)

SYM_CODE_START_LOCAL(gflux_detach_guest)
	UNWIND_HINT_UNDEFINED
	movq $0, ST_IN_APP(%rbx)
	leaq ENTRY_RSP0(%rbx), %rsp
	pushq $GFLUX_RING2_DS
	pushq ST_KERNEL_SP(%rbx)
	pushq $GUEST_FLAGS
	pushq $GFLUX_RING2_CS
	pushq ST_KERNEL_ENTRY(%rbx)
	CLEAR_SCRATCH
	iretq
SYM_CODE_END(gflux_detach_guest)

SYM_CODE_START_LOCAL(gflux_ring2_app_trap)
	UNWIND_HINT_UNDEFINED
	swapgs
	FENCE_SWAPGS_USER_ENTRY
	ASM_CLAC
	movq %rax, CPU(DT_SP)
	movq %rsp, %rax
	andq $-4096, %rsp
	addq $ST_FRAME_TOP, %rsp
	pushq 5*8(%rax)
	pushq 4*8(%rax)
	pushq 2*8(%rax)
	pushq $0
	pushq $-1
	pushq CPU(DT_SP)
	PUSH_USER_REST
	movq %rsp, %rbx
	movq %rax, %r12
	movq 0(%r12), %rcx
	movq %rcx, ST_VECTOR(%rbx)
	movq 8(%r12), %rax
	movq %rax, ST_ERROR(%rbx)
	movq %cr2, %rax
	movq %rax, ST_ADDRESS(%rbx)
	VA_SHIFT
	SWITCHER_GS_TO_GUEST
	cmpq $32, ST_VECTOR(%rbx)
	jae 1f
	movq $SW_EXIT_EXCEPTION, ST_EXIT(%rbx)
	jmp gflux_detach_guest
1:	movq $0, ST_IN_APP(%rbx)
	movq $SW_EXIT_EVENT, ST_EXIT(%rbx)
	swapgs
	PKRS 0
	LINUX_GS
	movq CPU(DT_VCPU), %rdi
	movq ST_KERNEL_ENTRY(%rbx), %rax
	movq %rax, VCPU_CALL_IP(%rdi)
	movq ST_KERNEL_SP(%rbx), %rax
	movq %rax, VCPU_CALL_SP(%rdi)
	movq $GUEST_FLAGS, VCPU_CALL_FLAGS(%rdi)
	HOST_STACKS
	movq %r12, %rsi
	jmp gflux_detach_irq
SYM_CODE_END(gflux_ring2_app_trap)

SYM_CODE_START_LOCAL(gflux_ring2_guest_trap)
	UNWIND_HINT_UNDEFINED
	swapgs
	FENCE_SWAPGS_USER_ENTRY
	ASM_CLAC
	pushq %rax
	PUSH_USER_REST
	movq %rsp, %r13
	PKRS 0
	LINUX_GS
	HOST_STACKS
	cld
	cmpq $32, TRAP_GPRS*8(%r13)
	jb 1f
	movq CPU(DT_VCPU), %rdi
	addq $VCPU_IRQ, %rdi
	movq %r13, %rsi
	movl $TRAP_WORDS, %ecx
	rep movsq
	leaq TRAP_GPRS*8(%r13), %rsi
	jmp gflux_detach_irq
1:	movq %cr2, %r12
	movq PER_CPU_VAR(pcpu_hot + X86_top_of_stack), %rsp
	subq $PTREGS_SIZE, %rsp
	ENCODE_FRAME_POINTER
	subq $TRAP_WORDS*8, %rsp
	movq %rsp, %rdi
	movq %r13, %rsi
	movl $TRAP_WORDS, %ecx
	rep movsq
	SWITCHER_MITIGATION_ENTER
	movq CPU(DT_VCPU), %rdi
	movq %rsp, %rsi
	movq %r12, %rdx
	call gflux_detach_trap
	testb %al, %al
	jz 2f
	SWITCHER_MITIGATION_EXIT
	jmp gflux_detach_restore
2:	SWITCHER_MITIGATION_EXIT
	movq 17*8(%rsp), %rcx
	movq 20*8(%rsp), %rsp
	movl $GUEST_FLAGS, %r11d
	movl $__NR_exit_group, %eax
	movl $1, %edi
	swapgs
	jmp __SCT__gflux_host_syscall
SYM_CODE_END(gflux_ring2_guest_trap)

SYM_CODE_START_LOCAL(gflux_detach_restore)
	UNWIND_HINT_UNDEFINED
	GUEST_STACKS
	cld
	movq %rsp, %rsi
	movq CPU(DT_STACK), %rdi
	addq $ENTRY_RSP0-TRAP_WORDS*8, %rdi
	movq %rdi, %rsp
	movl $TRAP_WORDS, %ecx
	rep movsq
	movq CPU(DT_STACK), %rbx
	EXECUTION_GS
	PKRS GFLUX_PKRS_GUEST
	/* An IRQ may have interrupted CPL2 between the final pending
	 * check and IRET. The state page already has the full app frame.
	 */
	cmpq $0, ST_IN_APP(%rbx)
	je 1f
	cmpq $0, ST_PENDING(%rbx)
	jne .Lpending
1:	popq %r15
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
	addq $16, %rsp
	swapgs
	iretq
SYM_CODE_END(gflux_detach_restore)

/* Both CPL3 and CPL2 take IRQs on the vCPU's scratch page. Transfer
 * the frame to the Linux entry stack only when actually forwarding it.
 */
SYM_CODE_START_LOCAL(gflux_detach_irq)
	UNWIND_HINT_UNDEFINED
	cld
	movq CPU(DT_SP0), %rdi
	subq $56, %rdi
	movq %rdi, %rsp
	movl $7, %ecx
	rep movsq
	SWITCHER_MITIGATION_ENTER
	movabsq $DT_RESUME, %rax
	movq %rax, 16(%rsp)
	movq $__USER_CS, 24(%rsp)
	movq $GUEST_FLAGS, 32(%rsp)
	movq CPU(DT_STATE), %rax
	movq ST_HOST_SP(%rax), %rax
	movq %rax, 40(%rsp)
	movq $__USER_DS, 48(%rsp)
	popq %rcx
	addq $8, %rsp
	xorl %edi, %edi
	CLEAR_SCRATCH
	imulq $SW_STUB_SIZE, %rcx, %rax
	leaq gflux_switcher_stubs+SW_IRQ_LANDING(%rax), %rax
	JMP_NOSPEC rax
SYM_CODE_END(gflux_detach_irq)

#include "entry/stubs.h"

/* Position-independent Linux user return. No stack or TLS accesses. */
.pushsection .rodata,"a"
.globl gflux_landing_start, gflux_landing_end
gflux_landing_start:
	syscall
	movq %rax, %r10
	movl $GFLUX_HYPERCALL_KERNEL_RET, %eax
	syscall
	ud2
gflux_landing_end:
.popsection
