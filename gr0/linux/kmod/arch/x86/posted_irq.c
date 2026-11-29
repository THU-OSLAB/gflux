// SPDX-License-Identifier: GPL-2.0
#define pr_fmt(fmt) "flux_posted_irq: " fmt

#include <linux/errno.h>
#include <linux/module.h>
#include <linux/preempt.h>
#include <linux/rcupdate.h>

#include "posted_irq.h"
#include "compat/symbols.h"

int flux_posted_irq_claim(struct flux_posted_irq *irq,
			  flux_posted_irq_fn handler)
{
	struct module *(*module_text)(unsigned long);
	int (*core_text)(unsigned long);
	flux_posted_irq_fn previous;
	struct module *owner;
	flux_posted_irq_fn *slot;
	int ret = 0;

	if (!handler || irq->slot)
		return -EINVAL;
	/* Stock kernels export the setter, but no getter. Refuse unsupported
	 * layouts instead of installing a callback that cannot be restored.
	 */
	slot = (void *)flux_lookup_symbol("kvm_posted_intr_wakeup_handler");
	module_text = (void *)flux_lookup_symbol("__module_text_address");
	core_text = (void *)flux_lookup_symbol("core_kernel_text");
	if (!slot || !module_text || !core_text)
		return -ENOENT;

	preempt_disable();
	previous = READ_ONCE(*slot);
	owner = module_text((unsigned long)previous);
	if (!previous || previous == handler ||
	    (owner ? !try_module_get(owner) :
		     !core_text((unsigned long)previous))) {
		ret = -EBUSY;
		goto out;
	}
	/* Publish saved state before an IRQ can enter the replacement. Pin a
	 * module-owned original until it has been restored and IRQs drained.
	 */
	irq->previous = previous;
	irq->handler = handler;
	irq->owner = owner;
	irq->slot = slot;
	if (cmpxchg(slot, previous, handler) != previous) {
		irq->slot = NULL;
		irq->previous = NULL;
		irq->owner = NULL;
		module_put(owner);
		ret = -EAGAIN;
	}
out:
	preempt_enable();
	return ret;
}

void flux_posted_irq_forward(const struct flux_posted_irq *irq)
{
	flux_posted_irq_fn previous = READ_ONCE(irq->previous);

	if (previous)
		previous();
}

void flux_posted_irq_release(struct flux_posted_irq *irq)
{
	if (!irq->slot)
		return;
	/* Do not overwrite a newer owner. The global slot must no longer point
	 * into this module before its text or per-CPU state can be released.
	 */
	if (cmpxchg(irq->slot, irq->handler, irq->previous) != irq->handler)
		pr_warn("callback changed by another owner; preserving it\n");
	/* Like the kernel setter's NULL path, wait for pre-existing hard IRQs.
	 * Restoring a non-NULL handler through that setter alone does not wait.
	 */
	synchronize_rcu();
	module_put(irq->owner);
	irq->slot = NULL;
	irq->previous = NULL;
	irq->owner = NULL;
}
