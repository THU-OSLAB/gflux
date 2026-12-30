/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Task-owned x86-64 XSAVE state.
 *
 * The guest keeps one PAGE_SIZE-aligned xstate image at the top of each
 * task stack (task_xstate(task)) rather than using upstream fpstate buffers.
 * Application FPU registers remain live while the guest kernel runs;
 * gflux_fpu_save() spills them on context switch or kernel SIMD entry and
 * sets TIF_NEED_FPU_LOAD for the next user return.
 */
#ifndef _ASM_GFLUX_FPU_H
#define _ASM_GFLUX_FPU_H

#include <linux/bug.h>
#include <linux/kernel.h>
#include <linux/types.h>
#include <asm/extable.h>
#include <asm/page.h>

/*
 * Legacy x87/SSE save area (first 512 bytes of XSAVE).
 */
struct fxregs_state {
	u16 cwd; /* Control Word */
	u16 swd; /* Status Word */
	u16 twd; /* Tag Word */
	u16 fop; /* Last Instruction Opcode */
	union {
		struct {
			u64 rip; /* Instruction Pointer */
			u64 rdp; /* Data Pointer */
		};
		struct {
			u32 fip; /* FPU IP Offset */
			u32 fcs; /* FPU IP Selector */
			u32 foo; /* FPU Operand Offset */
			u32 fos; /* FPU Operand Selector */
		};
	};
	u32 mxcsr;      /* MXCSR Register State */
	u32 mxcsr_mask; /* MXCSR Mask */
	u32 st_space[32];  /* 8x16 bytes for x87/MMX registers */
	u32 xmm_space[64]; /* 16x16 bytes for XMM registers */
	u32 padding[12];
	union {
		u32 padding1[12];
		u32 sw_reserved[12];
	};
} __aligned(16);

#define MXCSR_DEFAULT 0x1f80

/* Architectural XSAVE component indices. */
enum xfeature {
	XFEATURE_FP,
	XFEATURE_SSE,
	XFEATURE_YMM,
	XFEATURE_BNDREGS,
	XFEATURE_BNDCSR,
	XFEATURE_OPMASK,
	XFEATURE_ZMM_Hi256,
	XFEATURE_Hi16_ZMM,
	XFEATURE_PT_UNIMPLEMENTED_SO_FAR,
	XFEATURE_PKRU,
	XFEATURE_PASID,
	XFEATURE_CET_USER,
	XFEATURE_CET_KERNEL,
	XFEATURE_RSRVD_COMP_13,
	XFEATURE_RSRVD_COMP_14,
	XFEATURE_LBR,
	XFEATURE_RSRVD_COMP_16,
	XFEATURE_XTILE_CFG,
	XFEATURE_XTILE_DATA,
	XFEATURE_APX,

	XFEATURE_MAX,
};

#define XFEATURE_MASK_FP		(1 << XFEATURE_FP)
#define XFEATURE_MASK_SSE		(1 << XFEATURE_SSE)
#define XFEATURE_MASK_YMM		(1 << XFEATURE_YMM)
#define XFEATURE_MASK_BNDREGS		(1 << XFEATURE_BNDREGS)
#define XFEATURE_MASK_BNDCSR		(1 << XFEATURE_BNDCSR)
#define XFEATURE_MASK_OPMASK		(1 << XFEATURE_OPMASK)
#define XFEATURE_MASK_ZMM_Hi256		(1 << XFEATURE_ZMM_Hi256)
#define XFEATURE_MASK_Hi16_ZMM		(1 << XFEATURE_Hi16_ZMM)
#define XFEATURE_MASK_PT		(1 << XFEATURE_PT_UNIMPLEMENTED_SO_FAR)
#define XFEATURE_MASK_PKRU		(1 << XFEATURE_PKRU)
#define XFEATURE_MASK_PASID		(1 << XFEATURE_PASID)
#define XFEATURE_MASK_CET_USER		(1 << XFEATURE_CET_USER)
#define XFEATURE_MASK_CET_KERNEL	(1 << XFEATURE_CET_KERNEL)
#define XFEATURE_MASK_LBR		(1 << XFEATURE_LBR)
#define XFEATURE_MASK_XTILE_CFG		(1 << XFEATURE_XTILE_CFG)
#define XFEATURE_MASK_XTILE_DATA	(1 << XFEATURE_XTILE_DATA)
#define XFEATURE_MASK_APX		(1 << XFEATURE_APX)

#define XFEATURE_MASK_FPSSE		(XFEATURE_MASK_FP | XFEATURE_MASK_SSE)
#define XFEATURE_MASK_AVX512 \
	(XFEATURE_MASK_OPMASK | XFEATURE_MASK_ZMM_Hi256 | XFEATURE_MASK_Hi16_ZMM)
#define XFEATURE_MASK_XTILE		(XFEATURE_MASK_XTILE_DATA | XFEATURE_MASK_XTILE_CFG)

#define GFLUX_XSAVE_MASK \
	(XFEATURE_MASK_FPSSE | XFEATURE_MASK_YMM | XFEATURE_MASK_AVX512)
#define FIRST_EXTENDED_XFEATURE		XFEATURE_YMM

struct xstate_header {
	u64 xfeatures;
	u64 xcomp_bv;
	u64 reserved[6];
} __packed;

struct xregs_state {
	struct fxregs_state i387;
	struct xstate_header header;
	u8 extended_state_area[];
} __packed __aligned(64);

/* Sized to PAGE_SIZE to match the task-stack xstate slot and init_task_xstate. */
union fpregs_state {
	struct fxregs_state fxsave;
	struct xregs_state xsave;
	u8 __padding[PAGE_SIZE];
};

extern union fpregs_state init_task_xstate;
extern unsigned int gflux_xstate_copy_size;

/* 64-bit XSAVE64/XRSTOR64 using (%rdi) as the memory operand. */
#define XSAVE  ".byte 0x48, 0x0f, 0xae, 0x27"
#define XRSTOR ".byte 0x48, 0x0f, 0xae, 0x2f"

/*
 * @result receives 0 on success or the trap number on exception-table fixup.
 */
#define XSTATE_OP(op, st, lmask, hmask, result)				\
	asm volatile("1:" op "\n\t"					\
		     "xor %[err], %[err]\n"				\
		     "2:\n\t" _ASM_EXTABLE_TYPE(1b, 2b,			\
						EX_TYPE_FAULT_MCE_SAFE)	\
		     : [err] "=a"(result)				\
		     : "D"(st), "m"(*st), "a"(lmask), "d"(hmask)	\
		     : "memory")

/*
 * Save a self-contained XSAVE image into @xstate. Caller must disable
 * preemption if @xstate is task-owned.
 */
static __always_inline void save_xstate_full(struct xregs_state *xstate)
{
	int err;
	u64 mask = GFLUX_XSAVE_MASK;

	XSTATE_OP(XSAVE, xstate, (u32)mask, (u32)(mask >> 32), err);
	WARN_ON_ONCE(err);
}

static __always_inline bool xstate_header_valid(const struct xregs_state *xstate)
{
	u64 mask = GFLUX_XSAVE_MASK;
	int i;

	if (xstate->header.xfeatures & ~mask)
		return false;
	if (xstate->header.xcomp_bv)
		return false;
	for (i = 0; i < ARRAY_SIZE(xstate->header.reserved); i++) {
		if (xstate->header.reserved[i])
			return false;
	}

	return true;
}

/*
 * Restore @xstate into hardware registers. Returns -1 if the header is
 * rejected or XRSTOR faults (e.g., malformed MXCSR from sigreturn), so
 * callers can fall back to init_task_xstate.
 */
static __always_inline int restore_xstate(struct xregs_state *xstate)
{
	int err;
	u64 mask = GFLUX_XSAVE_MASK;

	if (unlikely(!xstate_header_valid(xstate)))
		return -1;

	XSTATE_OP(XRSTOR, xstate, (u32)mask, (u32)(mask >> 32), err);
	return err ? -1 : 0;
}

struct task_struct;
struct cpuinfo_x86;

void gflux_fpu_save(struct task_struct *task);
void gflux_fpu_sync(void);
int copy_fpstate(struct task_struct *task);
void gflux_fpu_init_cpu(struct cpuinfo_x86 *cpu);

#endif /* _ASM_GFLUX_FPU_H */
