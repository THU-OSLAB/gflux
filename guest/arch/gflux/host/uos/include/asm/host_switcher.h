/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_GFLUX_UOS_HOST_SWITCHER_H
#define _ASM_GFLUX_UOS_HOST_SWITCHER_H

/* Host/uos side of the guest switcher; the shared interface and the per-CPU
 * state page are in asm/switcher.h. The host calls live in kernel/platform.c.
 */
#define GFLUX_HOST_KERNEL_EXCEPTIONS 1
#define GFLUX_HOST_PUBLISHES 0

#include <linux/compiler.h>

#include <gflux/linux/switcher.h>

struct pt_regs;

__noreturn void gflux_kernel_exception(struct pt_regs *regs, unsigned long vector,
				       unsigned long error, unsigned long address,
				       unsigned long cookie);

#endif /* _ASM_GFLUX_UOS_HOST_SWITCHER_H */
