/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _FLUX_RISCV_GATE_H
#define _FLUX_RISCV_GATE_H

#define FLUX_PKRU 0x8c0
#define FLUX_PKPREV 0x8c1
#define FLUX_CSR_USTATUS 0x000
#define FLUX_CSR_UIE 0x004
#define FLUX_CSR_USCRATCH 0x040
#define FLUX_USTATUS_UIE 0x1
#define FLUX_RISCV_LOAD_KEY_FAULT 24
#define FLUX_RISCV_STORE_KEY_FAULT 25
#define FLUX_RISCV_ACCESS_FAULT 26
#define FLUX_MPK_APP_PKRU 0x84
#define FLUX_MPK_KERNEL_PKRU 0

#define FLUX_USTATUS_UFAULT 0x100
#define FLUX_USTATUS_UPIE 0x10

/* Entry publishes KERNEL before C; RETURN covers the final register restore. */
#define FLUX_GATE_BOOT 0
#define FLUX_GATE_KERNEL 1
#define FLUX_GATE_RETURN 2
#define FLUX_GATE_ENTER 3

/* Register-image origin determines C-call normalization and return semantics. */
#define FLUX_REG_NATIVE 0
#define FLUX_REG_CCALL 1
#define FLUX_REG_IRQ 2
#define FLUX_REG_ENV 3
/* Internal C packet: callee state is still live until a full exit needs it. */
#define FLUX_REG_CCALL_RAW 4
#define FLUX_REG_ECALL 5
#define FLUX_RISCV_ECALL_BYTES 4

#define FLUX_CALL_RETURN 0
#define FLUX_CALL_EXIT 1
#define FLUX_CALL_ENTER 2
#if !defined(__ASSEMBLY__) && !defined(__ASSEMBLER__)

/*
 * USCRATCH points here on each CPU. Entry uses this trusted record
 * before it has a kernel stack or a valid host TP/GP. Keep Linux capabilities
 * in the host binding which embeds this ISA record, outside the assembly ABI.
 */
struct flux_riscv_gate {
	/* Kernel per-CPU offset and native C ABI required by host callbacks. */
	unsigned long offset;
	unsigned long host_tp;
	unsigned long host_gp;

	/* Trusted entry stack and the currently published transition phase. */
	unsigned long stack;
	unsigned long phase;

	/* Entry saves these before it can allocate a complete pt_regs frame. */
	unsigned long t0;
	unsigned long t1;
	unsigned long t2;
	unsigned long sp;
	unsigned long cpu;

	/* Live C-call frame used if late user work upgrades the fast return. */
	unsigned long return_frame;

	/* Physical per-CPU base installed into the kernel's reserved s11. */
	unsigned long pcpu;
};

static inline struct flux_riscv_gate *flux_riscv_gate(void)
{
	struct flux_riscv_gate *gate;

	asm volatile("csrr %0, %1" : "=r"(gate) : "i"(FLUX_CSR_USCRATCH));
	return gate;
}
#endif
#endif /* _FLUX_RISCV_GATE_H */
