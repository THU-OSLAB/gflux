/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Kernel-mode SIMD on both hosts. The application's FPU registers stay live
 * while the guest kernel runs; kernel_fpu_begin() stores them into the task,
 * which reloads them on return to the application, and then hands the
 * registers to the caller until kernel_fpu_end().
 */
#ifndef _ASM_GFLUX_FPU_API_H
#define _ASM_GFLUX_FPU_API_H

#include <linux/percpu-defs.h>
#include <asm/fpu.h>
#include <asm/cpufeature.h>
#include <asm/percpu.h>

#define KFPU_387 _BITUL(0)
#define KFPU_MXCSR _BITUL(1)

/* Set while this CPU is inside a kernel_fpu_begin()/kernel_fpu_end() section. */
DECLARE_PER_CPU(bool, in_kernel_fpu);

void kernel_fpu_begin_mask(unsigned int kfpu_mask);
void kernel_fpu_end(void);

static inline void kernel_fpu_begin(void)
{
	kernel_fpu_begin_mask(KFPU_MXCSR);
}

/*
 * A section runs with softirqs disabled (or with interrupts disabled), and
 * guest interrupts arrive only where the guest kernel enables interrupts.
 * The one context that can find the registers in use is a hard interrupt
 * taken because a section re-enabled interrupts; it must fall back to
 * integer code.
 */
static inline bool irq_fpu_usable(void)
{
	return !this_cpu_read(in_kernel_fpu);
}

#endif /* _ASM_GFLUX_FPU_API_H */
