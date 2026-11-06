/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_FLUX_RISCV_HOST_TLS_H
#define _ASM_FLUX_RISCV_HOST_TLS_H

#include <asm/irqflags.h>

void flux_riscv_host_fcsr_save(unsigned int *value);
void flux_riscv_host_fcsr_restore(const unsigned int *value);

static inline void flux_host_call_restore_fsbase(unsigned long value)
{
	asm volatile("mv tp, %0" : : "r"(value) : "memory");
}

static inline unsigned long flux_host_fsbase(void)
{
	return flux_riscv_gate()->host_tp;
}

static inline void flux_riscv_rebind_cpu(void)
{
	struct flux_riscv_gate *gate = flux_riscv_gate();

	/* Native callees may preserve a source CPU's s11 across scheduling. */
	asm volatile("mv s11, %0\n\tmv tp, %1"
		     : : "r"(gate->pcpu), "r"(gate->host_tp) : "memory");
}

#define FLUX_HOST_CALL_BEGIN(__flags, __fsbase)          \
	unsigned long __flags = arch_local_irq_save();   \
	unsigned int __fsbase;                          \
	flux_host_call_restore_fsbase(flux_host_fsbase()); \
	flux_riscv_host_fcsr_save(&__fsbase)
#define FLUX_HOST_CALL_END(__flags, __fsbase)            \
	do {                                             \
		flux_riscv_rebind_cpu();                  \
		flux_riscv_host_fcsr_restore(&__fsbase);   \
		arch_local_irq_restore(__flags);         \
	} while (0)

#endif
