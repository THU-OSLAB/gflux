// SPDX-License-Identifier: GPL-2.0
#define pr_fmt(fmt) "gflux_x86: " fmt

#include <linux/errno.h>
#include <linux/init.h>
#include <linux/printk.h>

#include "cpu_regs.h"
#include "symbols.h"

#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 19, 0)
unsigned long (*gflux_cr4_read_shadow)(void) __ro_after_init;
void (*gflux_cr4_update_irqsoff)(unsigned long set, unsigned long clear) __ro_after_init;

int __init gflux_cr4_resolve(void)
{
	gflux_cr4_read_shadow = (void *)gflux_lookup_symbol("cr4_read_shadow");
	gflux_cr4_update_irqsoff =
		(void *)gflux_lookup_symbol("cr4_update_irqsoff");
	if (!gflux_cr4_read_shadow || !gflux_cr4_update_irqsoff) {
		pr_err("host CR4 helpers unavailable\n");
		return -ENOENT;
	}
	return 0;
}
#endif
