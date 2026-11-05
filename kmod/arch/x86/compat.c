// SPDX-License-Identifier: GPL-2.0
#define pr_fmt(fmt) "flux_x86: " fmt

#include <linux/errno.h>
#include <linux/init.h>
#include <linux/irqflags.h>
#include <linux/printk.h>

#include "compat.h"
#include "compat/symbols.h"

#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 19, 0)
static unsigned long (*host_cr4_read_shadow)(void) __ro_after_init;
static void (*host_cr4_update_irqsoff)(unsigned long set,
				      unsigned long clear) __ro_after_init;

int __init flux_x86_compat_init(void)
{
	host_cr4_read_shadow = (void *)flux_lookup_symbol("cr4_read_shadow");
	host_cr4_update_irqsoff =
		(void *)flux_lookup_symbol("cr4_update_irqsoff");
	if (!host_cr4_read_shadow || !host_cr4_update_irqsoff) {
		pr_err("host CR4 helpers unavailable\n");
		return -ENOENT;
	}
	return 0;
}

unsigned long flux_cr4_read_shadow(void)
{
	return host_cr4_read_shadow();
}

static void flux_cr4_update(unsigned long set, unsigned long clear)
{
	unsigned long flags;

	/* Match the host cr4_set_bits()/cr4_clear_bits() IRQ discipline. */
	local_irq_save(flags);
	host_cr4_update_irqsoff(set, clear);
	local_irq_restore(flags);
}

void flux_cr4_set_bits(unsigned long mask)
{
	flux_cr4_update(mask, 0);
}

void flux_cr4_clear_bits(unsigned long mask)
{
	flux_cr4_update(0, mask);
}
#endif
