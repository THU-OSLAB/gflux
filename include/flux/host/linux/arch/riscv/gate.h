/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _FLUX_LINUX_RISCV_GATE_H
#define _FLUX_LINUX_RISCV_GATE_H

#include <flux/arch/riscv/gate.h>

/* Linux capabilities follow the ISA prefix; assembly never interprets them. */
struct flux_linux_riscv_gate {
	struct flux_riscv_gate arch;
	long uintr_fd;
	long mpk_fd;
};

static inline struct flux_linux_riscv_gate *flux_linux_riscv_gate(void)
{
	return (struct flux_linux_riscv_gate *)flux_riscv_gate();
}

#endif /* _FLUX_LINUX_RISCV_GATE_H */
