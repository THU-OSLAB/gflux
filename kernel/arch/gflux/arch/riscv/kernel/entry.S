/* SPDX-License-Identifier: GPL-2.0 */
#include <linux/linkage.h>
#include <asm/asm-offsets.h>
#include <asm/asm-extable.h>
#include <flux/arch/riscv/gate.h>
.option norelax
.text

/* Native C is free to use s11. Re-establish the kernel ABI at every bridge. */
.macro LOAD_CPU_BASE rd, tmp
	csrr \tmp, FLUX_CSR_USCRATCH
	ld \rd, GATE_pcpu(\tmp)
.endm

.macro HOST_KERNEL_BRIDGE name
SYM_FUNC_START(\name)
	addi sp, sp, -16
	sd ra, 8(sp)
	sd s11, 0(sp)
	LOAD_CPU_BASE s11, t0
	call __\name
	ld s11, 0(sp)
	ld ra, 8(sp)
	addi sp, sp, 16
	ret
SYM_FUNC_END(\name)
.endm

/* Boot entries do not return and establish their first CPU before current. */
SYM_FUNC_START(flux_start_kernel)
	tail __flux_start_kernel
SYM_FUNC_END(flux_start_kernel)
#ifdef CONFIG_SMP
SYM_FUNC_START(flux_start_kernel_secondary)
	tail __flux_start_kernel_secondary
SYM_FUNC_END(flux_start_kernel_secondary)
#endif

#ifdef CONFIG_GFLUX_RISCV_MPK
HOST_KERNEL_BRIDGE flux_mpk_uaccess_init
#endif
HOST_KERNEL_BRIDGE flux_signal_handler
HOST_KERNEL_BRIDGE flux_sys_mmap
HOST_KERNEL_BRIDGE flux_kmalloc
HOST_KERNEL_BRIDGE flux_kfree
HOST_KERNEL_BRIDGE flux_is_kernel_memory
HOST_KERNEL_BRIDGE flux_kernel_exec

/* Native C may use floating point; kernel C preserves the caller's FCSR. */
SYM_FUNC_START(flux_riscv_host_fcsr_save)
	frcsr t0
	sw t0, 0(a0)
	fscsr zero
	ret
SYM_FUNC_END(flux_riscv_host_fcsr_save)

SYM_FUNC_START(flux_riscv_host_fcsr_restore)
	lw t0, 0(a0)
	fscsr t0
	ret
SYM_FUNC_END(flux_riscv_host_fcsr_restore)

/*
 * Native pthread stacks are private in the MPK host ABI. Kernel continuations
 * must use Flux-owned shared stacks before they can switch execution mms.
 */
SYM_FUNC_START(flux_arch_start_kernel)
	csrci FLUX_CSR_USTATUS, FLUX_USTATUS_UIE
	lla sp, init_stack
	li t0, BOOT_STACK_SIZE
	add sp, sp, t0
	tail start_kernel
SYM_FUNC_END(flux_arch_start_kernel)

#ifdef CONFIG_SMP
SYM_FUNC_START(flux_arch_start_secondary)
	csrci FLUX_CSR_USTATUS, FLUX_USTATUS_UIE
	mv sp, a1
	tail start_secondary
SYM_FUNC_END(flux_arch_start_secondary)
#endif

/*
 * MPK-style direct entry. Check the operand AFTER the CSR write: an application
 * may jump straight to the write with an arbitrary t0. Only the canonical
 * monitor policy can continue, and every successful path enters the stack
 * setup immediately below. No user-controlled indirect branch intervenes.
 */
.macro MPK_ENTER
#ifdef CONFIG_GFLUX_RISCV_MPK
	li t0, FLUX_MPK_KERNEL_PKRU
	csrw FLUX_PKRU, t0
	bnez t0, .Lbad_pkru
#endif
.endm

/* Hardware MPK reports the interrupted domain; trusted mode uses the gate. */
.macro READ_PREVIOUS rd, gate
#ifdef CONFIG_GFLUX_RISCV_MPK
	csrr \rd, FLUX_PKPREV
	seqz \rd, \rd
#else
	ld \rd, GATE_phase(\gate)
	addi \rd, \rd, -FLUX_GATE_KERNEL
	seqz \rd, \rd
#endif
.endm

/* SP points to an aligned pt_regs. Entry repairs the saved SP/t0-t2 below. */
.macro SAVE_GP
	sd ra, REG_ra(sp)
	sd sp, REG_sp(sp)
	sd gp, REG_gp(sp)
	sd tp, REG_tp(sp)
	sd t0, REG_t0(sp)
	sd t1, REG_t1(sp)
	sd t2, REG_t2(sp)
	sd s0, REG_s0(sp)
	sd s1, REG_s1(sp)
	sd a0, REG_a0(sp)
	sd a1, REG_a1(sp)
	sd a2, REG_a2(sp)
	sd a3, REG_a3(sp)
	sd a4, REG_a4(sp)
	sd a5, REG_a5(sp)
	sd a6, REG_a6(sp)
	sd a7, REG_a7(sp)
	sd s2, REG_s2(sp)
	sd s3, REG_s3(sp)
	sd s4, REG_s4(sp)
	sd s5, REG_s5(sp)
	sd s6, REG_s6(sp)
	sd s7, REG_s7(sp)
	sd s8, REG_s8(sp)
	sd s9, REG_s9(sp)
	sd s10, REG_s10(sp)
	sd s11, REG_s11(sp)
	sd t3, REG_t3(sp)
	sd t4, REG_t4(sp)
	sd t5, REG_t5(sp)
	sd t6, REG_t6(sp)
.endm

/* Raw syscall functions and asynchronous traps preserve the full FP image. */
.macro SAVE_FP
	fsd f0, REG_fp+0(sp)
	fsd f1, REG_fp+8(sp)
	fsd f2, REG_fp+16(sp)
	fsd f3, REG_fp+24(sp)
	fsd f4, REG_fp+32(sp)
	fsd f5, REG_fp+40(sp)
	fsd f6, REG_fp+48(sp)
	fsd f7, REG_fp+56(sp)
	fsd f8, REG_fp+64(sp)
	fsd f9, REG_fp+72(sp)
	fsd f10, REG_fp+80(sp)
	fsd f11, REG_fp+88(sp)
	fsd f12, REG_fp+96(sp)
	fsd f13, REG_fp+104(sp)
	fsd f14, REG_fp+112(sp)
	fsd f15, REG_fp+120(sp)
	fsd f16, REG_fp+128(sp)
	fsd f17, REG_fp+136(sp)
	fsd f18, REG_fp+144(sp)
	fsd f19, REG_fp+152(sp)
	fsd f20, REG_fp+160(sp)
	fsd f21, REG_fp+168(sp)
	fsd f22, REG_fp+176(sp)
	fsd f23, REG_fp+184(sp)
	fsd f24, REG_fp+192(sp)
	fsd f25, REG_fp+200(sp)
	fsd f26, REG_fp+208(sp)
	fsd f27, REG_fp+216(sp)
	fsd f28, REG_fp+224(sp)
	fsd f29, REG_fp+232(sp)
	fsd f30, REG_fp+240(sp)
	fsd f31, REG_fp+248(sp)
	frcsr t1
	sw t1, REG_fp+256(sp)
.endm

/* A C syscall gate promises only the LP64D callee-saved FP register set. */
.macro SAVE_FP_CALLEE
	fsd f8, REG_fp+64(sp)
	fsd f9, REG_fp+72(sp)
	fsd f18, REG_fp+144(sp)
	fsd f19, REG_fp+152(sp)
	fsd f20, REG_fp+160(sp)
	fsd f21, REG_fp+168(sp)
	fsd f22, REG_fp+176(sp)
	fsd f23, REG_fp+184(sp)
	fsd f24, REG_fp+192(sp)
	fsd f25, REG_fp+200(sp)
	fsd f26, REG_fp+208(sp)
	fsd f27, REG_fp+216(sp)
	frcsr t1
	sw t1, REG_fp+256(sp)
.endm

.macro CLEAR_FP_CALLER
	.irp reg, f0,f1,f2,f3,f4,f5,f6,f7,f10,f11,f12,f13,f14,f15,f16,f17,f28,f29,f30,f31
	fmv.d.x \reg, zero
	.endr
.endm

.macro RESTORE_FP
	lw t0, REG_fp+256(sp)
	fscsr t0
	fld f0, REG_fp+0(sp)
	fld f1, REG_fp+8(sp)
	fld f2, REG_fp+16(sp)
	fld f3, REG_fp+24(sp)
	fld f4, REG_fp+32(sp)
	fld f5, REG_fp+40(sp)
	fld f6, REG_fp+48(sp)
	fld f7, REG_fp+56(sp)
	fld f8, REG_fp+64(sp)
	fld f9, REG_fp+72(sp)
	fld f10, REG_fp+80(sp)
	fld f11, REG_fp+88(sp)
	fld f12, REG_fp+96(sp)
	fld f13, REG_fp+104(sp)
	fld f14, REG_fp+112(sp)
	fld f15, REG_fp+120(sp)
	fld f16, REG_fp+128(sp)
	fld f17, REG_fp+136(sp)
	fld f18, REG_fp+144(sp)
	fld f19, REG_fp+152(sp)
	fld f20, REG_fp+160(sp)
	fld f21, REG_fp+168(sp)
	fld f22, REG_fp+176(sp)
	fld f23, REG_fp+184(sp)
	fld f24, REG_fp+192(sp)
	fld f25, REG_fp+200(sp)
	fld f26, REG_fp+208(sp)
	fld f27, REG_fp+216(sp)
	fld f28, REG_fp+224(sp)
	fld f29, REG_fp+232(sp)
	fld f30, REG_fp+240(sp)
	fld f31, REG_fp+248(sp)
.endm

.macro RESTORE_FP_CALLEE
	lw t0, REG_fp+256(sp)
	fscsr t0
	fld f8, REG_fp+64(sp)
	fld f9, REG_fp+72(sp)
	fld f18, REG_fp+144(sp)
	fld f19, REG_fp+152(sp)
	fld f20, REG_fp+160(sp)
	fld f21, REG_fp+168(sp)
	fld f22, REG_fp+176(sp)
	fld f23, REG_fp+184(sp)
	fld f24, REG_fp+192(sp)
	fld f25, REG_fp+200(sp)
	fld f26, REG_fp+208(sp)
	fld f27, REG_fp+216(sp)
.endm

.macro RESTORE_GP
	ld ra, REG_ra(sp)
	ld gp, REG_gp(sp)
	ld tp, REG_tp(sp)
	ld t0, REG_t0(sp)
	ld t1, REG_t1(sp)
	ld t2, REG_t2(sp)
	ld s0, REG_s0(sp)
	ld s1, REG_s1(sp)
	ld a0, REG_a0(sp)
	ld a1, REG_a1(sp)
	ld a2, REG_a2(sp)
	ld a3, REG_a3(sp)
	ld a4, REG_a4(sp)
	ld a5, REG_a5(sp)
	ld a6, REG_a6(sp)
	ld a7, REG_a7(sp)
	ld s2, REG_s2(sp)
	ld s3, REG_s3(sp)
	ld s4, REG_s4(sp)
	ld s5, REG_s5(sp)
	ld s6, REG_s6(sp)
	ld s7, REG_s7(sp)
	ld s8, REG_s8(sp)
	ld s9, REG_s9(sp)
	ld s10, REG_s10(sp)
	ld s11, REG_s11(sp)
	ld t3, REG_t3(sp)
	ld t4, REG_t4(sp)
	ld t5, REG_t5(sp)
	ld t6, REG_t6(sp)
	ld sp, REG_sp(sp)
.endm

/*
 * Function entries use ra as the continuation. t0/t2 are entry scratch; all
 * arguments, t1 and the callee-saved state are captured before C can run.
 * USCRATCH remains the registered per-CPU record throughout this path.
 */
.macro ENTER_FUNCTION kind
	csrrci t0, FLUX_CSR_USTATUS, FLUX_USTATUS_UIE
	csrr t2, FLUX_CSR_USCRATCH
	sd t1, GATE_t1(t2)
	sd sp, GATE_sp(t2)
	ld t1, GATE_pcpu(t2)
	ld sp, PCPU_stack(t1)
	addi sp, sp, -REGS_SIZE
	andi sp, sp, -16
	/* Normalize the seven-register C packet before capturing the image. */
	.if \kind == FLUX_REG_CCALL
	mv a7, a0
	mv a0, a1
	mv a1, a2
	mv a2, a3
	mv a3, a4
	mv a4, a5
	mv a5, a6
	.endif
	SAVE_GP
	mv s11, t1
	/* Convert the captured UIE into the return frame's UPIE field. */
	sd t0, REG_status(sp)
	ld t0, GATE_sp(t2)
	sd t0, REG_sp(sp)
	ld t0, GATE_t1(t2)
	sd t0, REG_t1(sp)
	sd zero, REG_t0(sp)
	sd zero, REG_t2(sp)
	sd ra, REG_epc(sp)
	sd zero, REG_cause(sp)
	sd zero, REG_badaddr(sp)
	li t0, FLUX_MPK_APP_PKRU
	sd t0, REG_pkprev(sp)
	li t0, FLUX_MPK_KERNEL_PKRU
	sd t0, REG_pkru(sp)
	li t0, 1
	sd t0, REG_umode(sp)
	ld t0, GATE_phase(t2)
	sd t0, REG_phase(sp)
	lbu t0, PCPU_in_kernel(t1)
	sd t0, REG_in_kernel(sp)
	li t0, 1
	sb t0, PCPU_in_kernel(t1)
	li t0, FLUX_GATE_KERNEL
	sd t0, GATE_phase(t2)
	ld tp, GATE_tp(t2)
	ld gp, GATE_gp(t2)
	ld t0, REG_status(sp)
	andi t1, t0, 1
	slli t1, t1, 4
	andi t0, t0, FLUX_USTATUS_UFAULT
	or t0, t0, t1
	sd t0, REG_status(sp)
	li t0, \kind
	sd t0, REG_kind(sp)
.endm

/* Only the C packet and the state changed by this wrapper need spilling.
 * C preserves s0-s10/fs0-fs11; entry owns the application's saved s11.
 * Capture the remaining callee state after C returns only if
 * tracing, signals or a context-changing syscall requires a complete image.
 */
.macro SAVE_C_CALLEE
	sd s0, REG_s0(sp)
	sd s1, REG_s1(sp)
	sd s2, REG_s2(sp)
	sd s3, REG_s3(sp)
	sd s4, REG_s4(sp)
	sd s5, REG_s5(sp)
	sd s6, REG_s6(sp)
	sd s7, REG_s7(sp)
	sd s8, REG_s8(sp)
	sd s9, REG_s9(sp)
	sd s10, REG_s10(sp)
	/* The application's s11 was saved before installing the per-CPU base. */
	fsd f8, REG_fp+64(sp)
	fsd f9, REG_fp+72(sp)
	.irp n, 18,19,20,21,22,23,24,25,26,27
	fsd f\n, REG_fp+8*\n(sp)
	.endr
	frcsr t0
	sw t0, REG_fp+256(sp)
.endm

SYM_FUNC_START(flux_syscall_fast)
SYM_INNER_LABEL(flux_riscv_call_enter_begin, SYM_L_GLOBAL)
	MPK_ENTER
	/* Ordinary calls preserve live UIE; IRQs recognize this entry interval. */
	csrr t2, FLUX_CSR_USCRATCH
	mv t1, sp
	ld t3, GATE_pcpu(t2)
	ld sp, PCPU_stack(t3)
	addi sp, sp, -REGS_SIZE
	andi sp, sp, -16
	sd ra, REG_ra(sp)
	sd ra, REG_epc(sp)
	sd gp, REG_gp(sp)
	sd tp, REG_tp(sp)
	sd s11, REG_s11(sp)
	mv s11, t3
	sd a0, REG_a0(sp)
	sd a1, REG_a1(sp)
	sd a2, REG_a2(sp)
	sd a3, REG_a3(sp)
	sd a4, REG_a4(sp)
	sd a5, REG_a5(sp)
	sd a6, REG_a6(sp)
	/* IRQ entry may overwrite gate scratch; the live register survives it. */
	sd t1, REG_sp(sp)
	li t0, FLUX_REG_CCALL_RAW
	sd t0, REG_kind(sp)
	li t0, FLUX_GATE_KERNEL
	sd t0, GATE_phase(t2)
	li t0, 1
	sb t0, PCPU_in_kernel(t3)
	ld tp, GATE_tp(t2)
	ld gp, GATE_gp(t2)
	/* Standard C arguments: nr, six arguments, and the packet pointer. */
	mv a7, sp
	call flux_riscv_syscall_fast
SYM_INNER_LABEL(flux_riscv_call_enter_end, SYM_L_GLOBAL)
	beqz a1, .Lreturn_call
.Lfull_call:
	/* Only a full exit needs an atomic register image. */
	csrrci t0, FLUX_CSR_USTATUS, FLUX_USTATUS_UIE
	andi t1, t0, 1
	slli t1, t1, 4
	andi t0, t0, FLUX_USTATUS_UFAULT
	or t0, t0, t1
	sd t0, REG_status(sp)
	/* The C epilogue has restored the application's callee-saved state. */
	SAVE_C_CALLEE
	mv a2, a0
	mv a0, sp
	fscsr zero
	tail flux_riscv_syscall_cfull
SYM_INNER_LABEL(flux_riscv_call_decide_end, SYM_L_GLOBAL)
SYM_FUNC_END(flux_syscall_fast)

/* The assembly ABI keeps a7/a0-a5 and preserves the complete FP image. */
SYM_FUNC_START(flux_syscall)
SYM_FUNC_START(flux_syscall_dispatch)
SYM_INNER_LABEL(flux_riscv_native_enter_begin, SYM_L_GLOBAL)
	MPK_ENTER
	ENTER_FUNCTION FLUX_REG_NATIVE
SYM_INNER_LABEL(flux_riscv_native_enter_end, SYM_L_GLOBAL)
	SAVE_FP
	fscsr zero
	mv a0, sp
	call flux_riscv_syscall_native
	j .Lreturn_frame
SYM_FUNC_END(flux_syscall_dispatch)
SYM_FUNC_END(flux_syscall)

/* The signal restorer's SP already points to rt_sigframe. */
SYM_FUNC_START(flux_syscall_sigreturn_nostack)
	li a7, 139
	j flux_syscall
SYM_FUNC_END(flux_syscall_sigreturn_nostack)

/*
 * IRQ entry briefly exchanges t0 with USCRATCH while UIE is masked.
 * Native signals obtain the stable record from Linux, independently of this
 * transient CSR value. Restore it before allocating the private IRQ frame.
 */
SYM_FUNC_START(flux_uintr_handler)
	csrrw t0, FLUX_CSR_USCRATCH, t0
	sd t1, GATE_t1(t0)
	sd t2, GATE_t2(t0)
	sd sp, GATE_sp(t0)
	csrr t1, FLUX_CSR_USCRATCH
	sd t1, GATE_t0(t0)
	csrw FLUX_CSR_USCRATCH, t0
	READ_PREVIOUS t1, t0
	beqz t1, .Lfrom_app
	ld t1, GATE_phase(t0)
	li t2, FLUX_GATE_KERNEL
	bne t1, t2, .Lentry_stack
	ld sp, GATE_sp(t0)
	j .Lallocate
.Lfrom_app:
	ld t1, GATE_pcpu(t0)
	ld sp, PCPU_irq_stack(t1)
	bnez sp, .Lallocate
.Lentry_stack:
	ld sp, GATE_stack(t0)
.Lallocate:
	addi sp, sp, -REGS_SIZE
	andi sp, sp, -16
	SAVE_GP
	ld t1, GATE_sp(t0)
	sd t1, REG_sp(sp)
	ld t1, GATE_t0(t0)
	sd t1, REG_t0(sp)
	ld t1, GATE_t1(t0)
	sd t1, REG_t1(sp)
	ld t1, GATE_t2(t0)
	sd t1, REG_t2(sp)
	ld t1, GATE_phase(t0)
	sd t1, REG_phase(sp)
#ifdef CONFIG_GFLUX_RISCV_MPK
	csrr t1, FLUX_PKPREV
	/* A trap must not bypass a malformed PKRU write's following check. */
	beqz t1, .Lvalid_previous
	li t2, FLUX_MPK_APP_PKRU
	bne t1, t2, .Lbad_pkru
.Lvalid_previous:
#else
	READ_PREVIOUS t1, t0
	addi t1, t1, -1
	andi t1, t1, FLUX_MPK_APP_PKRU
#endif
	sd t1, REG_pkprev(sp)
	snez t1, t1
	sd t1, REG_umode(sp)
	sd zero, REG_pkru(sp)
	csrr t1, 0x041
	sd t1, REG_epc(sp)
	csrr t1, 0x042
	sd t1, REG_cause(sp)
	csrr t1, 0x043
	sd t1, REG_badaddr(sp)
	csrr t1, FLUX_CSR_USTATUS
	sd t1, REG_status(sp)
	ld tp, GATE_tp(t0)
	ld gp, GATE_gp(t0)
	ld t1, GATE_pcpu(t0)
	mv s11, t1
	lbu t2, PCPU_in_kernel(t1)
	sd t2, REG_in_kernel(sp)
	li t2, 1
	sb t2, PCPU_in_kernel(t1)
	li t2, FLUX_GATE_KERNEL
	sd t2, GATE_phase(t0)
.Lasync:
	SAVE_FP
	fscsr zero
	li t1, -1
	sd t1, REG_orig_a0(sp)
	li t1, FLUX_REG_IRQ
	sd t1, REG_kind(sp)
	mv a0, sp
	call flux_riscv_interrupt
.Lreturn_frame:
	mv a0, sp
	j flux_return_user
SYM_FUNC_END(flux_uintr_handler)

SYM_FUNC_START(flux_uintr_signal_stack)
	j flux_uintr_handler
SYM_FUNC_END(flux_uintr_signal_stack)

/*
 * Ordinary C return: every private read precedes closing kernel access. An interrupt
 * in the PKRU=0 exit window uses the protected entry stack, not the live SP.
 */
.Lreturn_call:
SYM_INNER_LABEL(flux_riscv_call_return_begin, SYM_L_GLOBAL)
	ld t0, PCPU_entry_stack(s11)
	sd sp, GATE_return_frame(t0)
	li t2, FLUX_GATE_RETURN
	sd t2, GATE_phase(t0)
	sb zero, PCPU_in_kernel(s11)
	/* Publish RETURN first: any later IRQ performs the same work check. */
	ld t3, PCPU_current(s11)
	ld t4, TI_flags(t3)
	li t5, EXIT_WORK_MASK
	and t4, t4, t5
	bnez t4, .Lcall_exit_work
	ld t4, TI_syscall_work(t3)
	andi t4, t4, SYSCALL_EXIT_WORK_MASK
	bnez t4, .Lcall_exit_work
	/* C preserves s0-s10/fs0-fs11; s11 is restored from the entry packet. */
	ld ra, REG_ra(sp)
	ld gp, REG_gp(sp)
	ld tp, REG_tp(sp)
	ld s11, REG_s11(sp)
	/* a0 is the direct C return value. */
	ld sp, REG_sp(sp)
#ifdef CONFIG_GFLUX_RISCV_MPK
	/* Protected entry clears caller scratch before closing kernel access. */
	CLEAR_FP_CALLER
	li a1, 0
	li a2, 0
	li a3, 0
	li a4, 0
	li a5, 0
	li a6, 0
	li a7, 0
	li t2, 0
	li t3, 0
	li t4, 0
	li t5, 0
	li t6, 0
	li t0, FLUX_MPK_APP_PKRU
	csrw FLUX_PKRU, t0
	li t2, FLUX_MPK_APP_PKRU
	bne t0, t2, .Lbad_pkru
	li t2, 0
	li t0, 0
	li t1, 0
#endif
	ret
.Lcall_exit_work:
	li a1, FLUX_CALL_EXIT
	j .Lfull_call
SYM_INNER_LABEL(flux_riscv_call_return_end, SYM_L_GLOBAL)

/*
 * A late IRQ may turn an ordinary return into a full exit. It resumes on
 * the still-owned C-call frame, with monitor authority retained by URET.
 */
SYM_FUNC_START(flux_riscv_finish_call)
	SAVE_C_CALLEE
	csrr t0, FLUX_CSR_USCRATCH
	ld tp, GATE_tp(t0)
	ld gp, GATE_gp(t0)
	ld s11, GATE_pcpu(t0)
	fscsr zero
	mv a1, a0
	mv a0, sp
	call flux_riscv_finish_syscall
	mv a0, sp
	j flux_return_user
SYM_FUNC_END(flux_riscv_finish_call)

SYM_FUNC_START(syscall_ret_to_user)
SYM_FUNC_START(flux_return_user)
	csrci FLUX_CSR_USTATUS, FLUX_USTATUS_UIE
	mv sp, a0
	csrr t0, FLUX_CSR_USCRATCH
	/* A kernel continuation may have migrated to another CPU. */
	ld t1, REG_umode(sp)
	bnez t1, .Lreturn_mode
	ld t1, REG_phase(sp)
	li t2, FLUX_GATE_KERNEL
	bne t1, t2, .Lreturn_mode
	ld t1, GATE_tp(t0)
	sd t1, REG_tp(sp)
	ld t1, GATE_gp(t0)
	sd t1, REG_gp(sp)
	ld t1, GATE_pcpu(t0)
	sd t1, REG_s11(sp)
.Lreturn_mode:
	ld t1, REG_phase(sp)
	sd t1, GATE_phase(t0)
	ld t1, GATE_pcpu(t0)
	ld t2, REG_in_kernel(sp)
	sb t2, PCPU_in_kernel(t1)
	ld t1, REG_epc(sp)
	csrw 0x041, t1
	ld t1, REG_cause(sp)
	csrw 0x042, t1
	ld t1, REG_badaddr(sp)
	csrw 0x043, t1
	ld t1, REG_status(sp)
	andi t1, t1, FLUX_USTATUS_UFAULT | FLUX_USTATUS_UPIE
	ld t2, REG_kind(sp)
	li t3, FLUX_REG_IRQ
	beq t2, t3, .Lrestore_status
	/* Non-IRQ continuations close any synchronous fault callback. */
	andi t1, t1, ~FLUX_USTATUS_UFAULT
.Lrestore_status:
	csrw FLUX_CSR_USTATUS, t1
#ifdef CONFIG_GFLUX_RISCV_MPK
	ld t1, REG_pkprev(sp)
	csrw FLUX_PKPREV, t1
	/* All trusted continuations retain the canonical monitor policy.
	 * Do not provide a third, frame-controlled privilege-opening gadget.
	 */
#endif
	/* Slow C-call exits have a complete, sanitized FP image as well. */
	RESTORE_FP
	RESTORE_GP
	.word 0x00200073
SYM_FUNC_END(flux_return_user)
SYM_FUNC_END(syscall_ret_to_user)

/* Env calls stay on the trusted stack and return using the C ABI. */
SYM_FUNC_START(flux_syscall_env)
	addi sp, sp, -REGS_SIZE
	SAVE_GP
	SAVE_FP_CALLEE
	LOAD_CPU_BASE s11, t0
	fscsr zero
	addi t0, sp, REGS_SIZE
	sd t0, REG_sp(sp)
	mv a0, sp
	call flux_riscv_syscall_env
	RESTORE_FP_CALLEE
	RESTORE_GP
	ret
SYM_FUNC_END(flux_syscall_env)

/* switch_to() saves the LP64D callee state; pt_regs owns the user image. */
SYM_FUNC_START(flux_switch_context)
	li t0, THREAD_sp
	add t0, a0, t0
	sd sp, 0(t0)
	sd ra, THREAD_ra-THREAD_sp(t0)
	sd s0, THREAD_s-THREAD_sp+0(t0)
	sd s1, THREAD_s-THREAD_sp+8(t0)
	sd s2, THREAD_s-THREAD_sp+16(t0)
	sd s3, THREAD_s-THREAD_sp+24(t0)
	sd s4, THREAD_s-THREAD_sp+32(t0)
	sd s5, THREAD_s-THREAD_sp+40(t0)
	sd s6, THREAD_s-THREAD_sp+48(t0)
	sd s7, THREAD_s-THREAD_sp+56(t0)
	sd s8, THREAD_s-THREAD_sp+64(t0)
	sd s9, THREAD_s-THREAD_sp+72(t0)
	sd s10, THREAD_s-THREAD_sp+80(t0)
	/* s11 always belongs to the CPU running this continuation. */
	fsd fs0, THREAD_fs-THREAD_sp+0(t0)
	fsd fs1, THREAD_fs-THREAD_sp+8(t0)
	fsd fs2, THREAD_fs-THREAD_sp+16(t0)
	fsd fs3, THREAD_fs-THREAD_sp+24(t0)
	fsd fs4, THREAD_fs-THREAD_sp+32(t0)
	fsd fs5, THREAD_fs-THREAD_sp+40(t0)
	fsd fs6, THREAD_fs-THREAD_sp+48(t0)
	fsd fs7, THREAD_fs-THREAD_sp+56(t0)
	fsd fs8, THREAD_fs-THREAD_sp+64(t0)
	fsd fs9, THREAD_fs-THREAD_sp+72(t0)
	fsd fs10, THREAD_fs-THREAD_sp+80(t0)
	fsd fs11, THREAD_fs-THREAD_sp+88(t0)
	frcsr t1
	sw t1, THREAD_fcsr-THREAD_sp(t0)
	mv s1, a1
	call flux_switch_prepare
	li t0, THREAD_sp
	add t0, s1, t0
	fld fs0, THREAD_fs-THREAD_sp+0(t0)
	fld fs1, THREAD_fs-THREAD_sp+8(t0)
	fld fs2, THREAD_fs-THREAD_sp+16(t0)
	fld fs3, THREAD_fs-THREAD_sp+24(t0)
	fld fs4, THREAD_fs-THREAD_sp+32(t0)
	fld fs5, THREAD_fs-THREAD_sp+40(t0)
	fld fs6, THREAD_fs-THREAD_sp+48(t0)
	fld fs7, THREAD_fs-THREAD_sp+56(t0)
	fld fs8, THREAD_fs-THREAD_sp+64(t0)
	fld fs9, THREAD_fs-THREAD_sp+72(t0)
	fld fs10, THREAD_fs-THREAD_sp+80(t0)
	fld fs11, THREAD_fs-THREAD_sp+88(t0)
	lw t1, THREAD_fcsr-THREAD_sp(t0)
	fscsr t1
	ld s0, THREAD_s-THREAD_sp+0(t0)
	ld s1, THREAD_s-THREAD_sp+8(t0)
	ld s2, THREAD_s-THREAD_sp+16(t0)
	ld s3, THREAD_s-THREAD_sp+24(t0)
	ld s4, THREAD_s-THREAD_sp+32(t0)
	ld s5, THREAD_s-THREAD_sp+40(t0)
	ld s6, THREAD_s-THREAD_sp+48(t0)
	ld s7, THREAD_s-THREAD_sp+56(t0)
	ld s8, THREAD_s-THREAD_sp+64(t0)
	ld s9, THREAD_s-THREAD_sp+72(t0)
	ld s10, THREAD_s-THREAD_sp+80(t0)
	ld ra, THREAD_ra-THREAD_sp(t0)
	ld sp, 0(t0)
	ret
SYM_FUNC_END(flux_switch_context)
SYM_FUNC_START(ret_from_fork_asm)
	mv a1, s0
	mv a2, s1
	tail flux_ret_from_fork
SYM_FUNC_END(ret_from_fork_asm)

SYM_FUNC_START(flux_copy_user)
	beqz a2, 2f
1: lbu t0, 0(a1)
3: sb t0, 0(a0)
	addi a0, a0, 1
	addi a1, a1, 1
	addi a2, a2, -1
	bnez a2, 1b
2: mv a0, a2
	ret
	_asm_extable 1b, 2b
	_asm_extable 3b, 2b
SYM_FUNC_END(flux_copy_user)

SYM_FUNC_START(flux_clear_user)
	beqz a1, 2f
1:	sb zero, 0(a0)
	addi a0, a0, 1
	addi a1, a1, -1
	bnez a1, 1b
2:	mv a0, a1
	ret
	_asm_extable 1b, 2b
SYM_FUNC_END(flux_clear_user)

SYM_FUNC_START(flux_riscv_fault_entry)
	csrci FLUX_CSR_USTATUS, FLUX_USTATUS_UIE
	LOAD_CPU_BASE s11, t0
	fscsr zero
	mv a0, sp
	call flux_riscv_fault
	mv a0, sp
	j flux_return_user
SYM_FUNC_END(flux_riscv_fault_entry)

#ifdef CONFIG_GFLUX_RISCV_MPK
/* A malformed entry/exit operand must never regain application control. */
.Lbad_pkru:
	j .Lbad_pkru
#endif
