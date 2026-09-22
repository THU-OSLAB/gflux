// SPDX-License-Identifier: GPL-2.0
/* MSI-X arch glue. Linux owns IRQ descriptors and MSI-X programming; R0 owns
 * the physical delivery destination and translates to existing notifications.
 * Affinity is fixed to the setup CPU (no silent success for migration).
 */
#include <linux/interrupt.h>
#include <linux/irq.h>
#include <linux/msi.h>
#include <linux/pci.h>
#include <linux/rcupdate.h>
#include <linux/slab.h>
#include <uapi/asm/gflux_boot.h>

struct gflux_device_irq {
	unsigned int irq, slot, cpu;
};
static struct gflux_device_irq __rcu *routes[GFLUX_DEVICE_IRQ_COUNT];

static long irq_service(unsigned long operation, unsigned long first, unsigned long second)
{
	long result = operation;

	asm volatile("int %3" : "+a"(result) : "D"(first), "S"(second),
		"i"(GFLUX_SERVICE_VECTOR) : "memory", "cc");
	return result;
}

static struct irq_chip gflux_msix_chip = {
	.name = "gflux-msix",
	.irq_mask = pci_msi_mask_irq,
	.irq_unmask = pci_msi_unmask_irq,
};

int arch_setup_msi_irq(struct pci_dev *dev, struct msi_desc *desc)
{
	struct gflux_device_irq *route;
	struct msi_msg msg = {};
	long slot, address, data;
	int irq, cpu, ret;

	if (!desc->pci.msi_attrib.is_msix)
		return -EOPNOTSUPP;
	route = kzalloc(sizeof(*route), GFP_KERNEL);
	if (!route)
		return -ENOMEM;
	irq = irq_alloc_desc(dev_to_node(&dev->dev));
	if (irq < 0) {
		kfree(route);
		return irq;
	}
	/* Binding captures the physical worker behind this logical Linux CPU. */
	cpu = get_cpu();
	slot = irq_service(GFLUX_SERVICE_IRQ_BIND, dev->bus->number << 8 | dev->devfn,
			   desc->msi_index);
	if (slot < 0) {
		put_cpu();
		ret = slot;
		goto free_desc;
	}
	irqd_set_single_target(irq_get_irq_data(irq));
	irq_data_update_affinity(irq_get_irq_data(irq), cpumask_of(cpu));
	irq_data_update_effective_affinity(irq_get_irq_data(irq), cpumask_of(cpu));
	put_cpu();
	address = irq_service(GFLUX_SERVICE_IRQ_MESSAGE, slot, 0);
	data = irq_service(GFLUX_SERVICE_IRQ_MESSAGE, slot, 2);
	if (slot >= GFLUX_DEVICE_IRQ_COUNT || address < 0 || data < 0) {
		ret = -EINVAL;
		goto unbind;
	}
	route->irq = irq;
	route->slot = slot;
	route->cpu = cpu;
	irq_set_chip_data(irq, route);
	irq_set_chip_and_handler(irq, &gflux_msix_chip, handle_simple_irq);
	irq_set_status_flags(irq, IRQ_NO_BALANCING);
	ret = irq_set_msi_desc(irq, desc);
	if (ret)
		goto unbind;
	rcu_assign_pointer(routes[slot], route);
	msg.address_lo = address;
	msg.data = data;
	pci_write_msi_msg(irq, &msg);
	return 0;
unbind:
	irq_service(GFLUX_SERVICE_IRQ_UNBIND, slot, 0);
free_desc:
	irq_free_desc(irq);
	kfree(route);
	return ret;
}

void arch_teardown_msi_irq(unsigned int irq)
{
	struct gflux_device_irq *route = irq_get_chip_data(irq);
	struct msi_desc *desc = irq_get_msi_desc(irq);

	if (WARN_ON_ONCE(!route))
		return;
	/* The device driver must already have stopped/reset DMA and free_irq'd
	 * its handler. Unbinding itself masks/flushes the physical table entry.
	 */
	WARN_ON_ONCE(irq_service(GFLUX_SERVICE_IRQ_UNBIND, route->slot, 0));
	rcu_assign_pointer(routes[route->slot], NULL);
	synchronize_rcu();
	irq_set_msi_desc(irq, NULL);
	/* irq_set_msi_desc(NULL) clears only irq_common_data's pointer. */
	desc->irq = 0;
	irq_free_desc(irq);
	kfree(route);
}

/* Called in hardirq context. RCU closes lookup versus descriptor teardown;
 * delayed notifications after unbind are harmless and never use freed IRQs.
 */
void gflux_handle_device_irq(unsigned int slot)
{
	struct gflux_device_irq *route;

	rcu_read_lock();
	route = rcu_dereference(routes[slot]);
	/* A late post racing unbind/rebind may still target the old worker. */
	if (route && route->cpu == smp_processor_id())
		generic_handle_irq(route->irq);
	rcu_read_unlock();
}
