// SPDX-License-Identifier: GPL-2.0
#include <linux/percpu.h>
#include <linux/export.h>
#include <uapi/gflux_abi.h>

/* The loader registers the current CPU's instance with r0 before enabling
 * notifications. Its initial zero value keeps early Linux IRQs disabled.
 */
DEFINE_PER_CPU_SHARED_ALIGNED(struct gflux_notify_state, gflux_irq_state);
EXPORT_PER_CPU_SYMBOL(gflux_irq_state);
