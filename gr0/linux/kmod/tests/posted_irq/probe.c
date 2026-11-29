// SPDX-License-Identifier: GPL-2.0
#include <linux/atomic.h>
#include <linux/cpu.h>
#include <linux/delay.h>
#include <linux/module.h>
#include <asm/apic.h>
#include <asm/irq_vectors.h>
#include "posted_irq.h"
#include "symbols.h"

static char *expected = "owner";
module_param(expected, charp, 0444);

static void send_wakeup(void *unused)
{
	apic->send_IPI_self(POSTED_INTR_WAKEUP_VECTOR);
}

static int __init probe_init(void)
{
	flux_posted_irq_fn *slot, target;
	atomic_t *owner, *client = NULL;
	int before_owner, before_client = 0;
	int ret = flux_compat_symbols_init();

	if (ret)
		return ret;
	slot = (void *)flux_lookup_symbol("kvm_posted_intr_wakeup_handler");
	owner = (void *)flux_lookup_symbol("posted_owner_hits");
	if (!strcmp(expected, "owner"))
		target = (void *)flux_lookup_symbol("posted_owner_irq");
	else if (!strcmp(expected, "override"))
		target = (void *)flux_lookup_symbol("posted_override_irq");
	else if (!strcmp(expected, "client")) {
		target = (void *)flux_lookup_symbol("posted_client_irq");
		client = (void *)flux_lookup_symbol("posted_client_hits");
		if (!client)
			return -ENOENT;
	} else
		return -EINVAL;
	if (!slot || !target || !owner || READ_ONCE(*slot) != target)
		return -ESTALE;
	before_owner = atomic_read(owner);
	if (client)
		before_client = atomic_read(client);
	cpus_read_lock();
	on_each_cpu(send_wakeup, NULL, 1);
	msleep(20);
	ret = atomic_read(owner) - before_owner >= num_online_cpus() &&
	      (!client ||
	       atomic_read(client) - before_client >= num_online_cpus());
	cpus_read_unlock();
	if (!ret || READ_ONCE(*slot) != target)
		return -EIO;
	pr_info("POSTED_PROBE_OK expected=%s owner_delta=%d\n", expected,
		atomic_read(owner) - before_owner);
	return 0;
}

static void __exit probe_exit(void)
{
}
module_init(probe_init);
module_exit(probe_exit);
MODULE_LICENSE("GPL");
