// SPDX-License-Identifier: GPL-2.0
/* MSI-X arch glue. Linux owns IRQ descriptors and MSI-X programming; host owns
 * the physical delivery destination and posts the guest event vector.
 * Affinity resolves an instance-local guest CPU to its home VM CPU.
 */
#include <linux/interrupt.h>
#include <linux/irq.h>
#include <linux/irqdesc.h>
#include <linux/msi.h>
#include <linux/pci.h>
#include <linux/rcupdate.h>
#include <linux/slab.h>

#include <asm/host_call.h>
#include <asm/host_irq.h>

#include <gflux/uos/boot.h>
#include <gflux/uos/event.h>
#include <gflux/uos/syscall.h>

struct gflux_device_irq {
	struct irq_desc *desc;
	unsigned int irq, slot, cpu, bdf, entry;
};
static struct gflux_device_irq __rcu *routes[GFLUX_EVENT_DEVICE_COUNT];

static int gflux_msix_affinity(struct irq_data *data, const struct cpumask *mask, bool force)
{
	struct gflux_device_irq *route = irq_data_get_irq_chip_data(data);
	struct gflux_irq_message message;
	struct msi_msg msg;
	unsigned int cpu = cpumask_any_and(mask, cpu_online_mask);
	long ret;

	if (cpu >= nr_cpu_ids)
		return -EINVAL;
	ret = gflux_abi_syscall4(GFLUX_HOST_SYSCALL_IRQ_BIND, route->bdf,
		route->entry, (unsigned long)&message, cpu);
	if (ret < 0)
		return ret;
	if (WARN_ON_ONCE(ret != route->slot))
		return -EINVAL;
	WRITE_ONCE(route->cpu, cpu);
	msg.address_lo = message.address_lo;
	msg.address_hi = message.address_hi;
	msg.data = message.data;
	pci_write_msi_msg(data->irq, &msg);
	irq_data_update_effective_affinity(data, cpumask_of(cpu));
	return IRQ_SET_MASK_OK;
}

static struct irq_chip gflux_msix_chip = {
	.name = "gflux-msix",
	.irq_mask = pci_msi_mask_irq,
	.irq_unmask = pci_msi_unmask_irq,
	.irq_set_affinity = gflux_msix_affinity,
};

int arch_setup_msi_irq(struct pci_dev *dev, struct msi_desc *desc)
{
	struct gflux_device_irq *route;
	struct msi_msg msg = {};
	struct gflux_irq_message message;
	long slot;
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
	/* Binding captures the VM CPU behind this logical Linux CPU. */
	cpu = get_cpu();
	slot = gflux_abi_syscall4(GFLUX_HOST_SYSCALL_IRQ_BIND, dev->bus->number << 8 | dev->devfn,
			   desc->msi_index, (unsigned long)&message, cpu);
	if (slot < 0) {
		put_cpu();
		ret = slot;
		goto free_desc;
	}
	irqd_set_single_target(irq_get_irq_data(irq));
	irq_data_update_affinity(irq_get_irq_data(irq), cpumask_of(cpu));
	irq_data_update_effective_affinity(irq_get_irq_data(irq), cpumask_of(cpu));
	put_cpu();
	if (slot >= GFLUX_EVENT_DEVICE_COUNT) {
		ret = -EINVAL;
		goto unbind;
	}
	route->irq = irq;
	route->desc = irq_to_desc(irq);
	route->slot = slot;
	route->cpu = cpu;
	route->bdf = dev->bus->number << 8 | dev->devfn;
	route->entry = desc->msi_index;
	irq_set_chip_data(irq, route);
	irq_set_chip_and_handler(irq, &gflux_msix_chip, handle_simple_irq);
	ret = irq_set_msi_desc(irq, desc);
	if (ret)
		goto unbind;
	rcu_assign_pointer(routes[slot], route);
	msg.address_lo = message.address_lo;
	msg.address_hi = message.address_hi;
	msg.data = message.data;
	pci_write_msi_msg(irq, &msg);
	return 0;
unbind:
	gflux_abi_syscall2(GFLUX_HOST_SYSCALL_IRQ_UNBIND, slot, 0);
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
	WARN_ON_ONCE(gflux_abi_syscall2(GFLUX_HOST_SYSCALL_IRQ_UNBIND, route->slot, 0));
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
	/* The host keeps the instance identity and forwards stale destinations. A
	 * retarget may race this lookup; the EQ is shared inside this instance.
	 */
	if (route)
		handle_irq_desc(route->desc);
	rcu_read_unlock();
}
