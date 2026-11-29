/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_GFLUX_FAULT_H
#define _ASM_GFLUX_FAULT_H

#include <linux/signal.h>
#include <linux/types.h>

struct pt_regs;

/* Decoded by the ISA adapter; flags use Linux FAULT_FLAG_* values. */
struct gflux_fault_context {
	unsigned long address;
	unsigned int flags;
	struct pt_regs *regs;
	bool in_kernel;
	bool deferred;
	bool interrupted_in_atomic;
	bool on_user_return;
	bool entry_frame;
};

bool gflux_resolve_user_fault(int *sigp, siginfo_t *si,
			     const struct gflux_fault_context *context);
void gflux_arch_defer_fault_signal(void);

#endif /* _ASM_GFLUX_FAULT_H */
