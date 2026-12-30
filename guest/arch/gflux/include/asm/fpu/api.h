/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Kernel-mode SIMD. The application's FPU registers stay live while the guest
 * kernel runs; kernel_fpu_begin() spills them into task_xstate(current) with
 * TIF_NEED_FPU_LOAD set, then hands the hardware registers to the caller until
 * kernel_fpu_end().
 */
#ifndef _ASM_GFLUX_FPU_API_H
#define _ASM_GFLUX_FPU_API_H

#include <linux/percpu-defs.h>
#include <asm/cpufeature.h>
#include <asm/fpu.h>
#include <asm/percpu.h>

#define KFPU_387	_BITUL(0)
#define KFPU_MXCSR	_BITUL(1)

/*
 * Per-CPU kernel-FPU ownership state. Recording how preemption was disabled
 * avoids pairing two separate booleans and ensures kernel_fpu_end() reverses
 * the exact matching disable call.
 */
enum gflux_kfpu_state {
	GFLUX_KFPU_NONE = 0,		/* hardware registers not owned by kernel SIMD */
	GFLUX_KFPU_PREEMPT_OFF,		/* entered with IRQs disabled (preempt_disable) */
	GFLUX_KFPU_BH_OFF,		/* entered with IRQs enabled (local_bh_disable) */
};

DECLARE_PER_CPU(enum gflux_kfpu_state, gflux_kfpu_state);

void kernel_fpu_begin_mask(unsigned int kfpu_mask);
void kernel_fpu_end(void);

static inline void kernel_fpu_begin(void)
{
	kernel_fpu_begin_mask(KFPU_MXCSR);
}

/*
 * A kernel-FPU section runs with softirqs disabled (or IRQs disabled), and
 * guest interrupts arrive only at IRQ-enabled points. A hard interrupt that
 * fires inside a section must fall back to integer code.
 */
static inline bool irq_fpu_usable(void)
{
	return this_cpu_read(gflux_kfpu_state) == GFLUX_KFPU_NONE;
}

#endif /* _ASM_GFLUX_FPU_API_H */
