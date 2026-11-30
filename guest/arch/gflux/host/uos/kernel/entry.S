/* SPDX-License-Identifier: GPL-2.0 */
/* host/uos boot entry into the guest Linux kernel. */

#include <linux/linkage.h>
#include <asm/asm-offsets.h>
#include <asm/percpu.h>
#include <asm/page.h>
#include <asm/thread_info.h>
#include <asm/host_call.h>

#include <gflux/uos/boot.h>

.pushsection .text, "ax"
/* The host enters the guest kernel through this sole boot entry. */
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
	movl $GFLUX_HOST_SYSCALL_SET_GSBASE, %eax
	GFLUX_HOST_SYSCALL_GATE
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
	movl $GFLUX_HOST_SYSCALL_MM_SWITCH, %eax
	GFLUX_HOST_SYSCALL_GATE
	testq %rax, %rax
	jne .Lgflux_boot_gs_rejected
	movq %r12, %rsp
	leaq __per_cpu_offset(%rip), %rax
	movq (%rax,%rbx,8), %rdi
	movl $GFLUX_HOST_SYSCALL_SET_GSBASE, %eax
	GFLUX_HOST_SYSCALL_GATE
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
