// SPDX-License-Identifier: GPL-2.0
/* Model another writer that replaces the slot without calling Flux. */
#include <linux/module.h>
#include <linux/preempt.h>
#include <linux/rcupdate.h>
#include "posted_irq.h"
#include "symbols.h"

static flux_posted_irq_fn *slot;
static flux_posted_irq_fn owner_irq;
static struct module *owner;

static void posted_override_irq(void)
{
	owner_irq();
}

static int __init override_init(void)
{
	struct module *(*module_text)(unsigned long);
	int ret = flux_compat_symbols_init();

	if (ret)
		return ret;
	slot = (void *)flux_lookup_symbol("kvm_posted_intr_wakeup_handler");
	owner_irq = (void *)flux_lookup_symbol("posted_owner_irq");
	module_text = (void *)flux_lookup_symbol("__module_text_address");
	if (!slot || !owner_irq || !module_text)
		return -ENOENT;
	preempt_disable();
	owner = module_text((unsigned long)owner_irq);
	ret = owner && try_module_get(owner);
	preempt_enable();
	if (!ret)
		return -EBUSY;
	WRITE_ONCE(*slot, posted_override_irq);
	return 0;
}

static void __exit override_exit(void)
{
	cmpxchg(slot, posted_override_irq, owner_irq);
	synchronize_rcu();
	module_put(owner);
}

module_init(override_init);
module_exit(override_exit);
MODULE_LICENSE("GPL");
