// SPDX-License-Identifier: GPL-2.0+
/*
 * Guest interrupts on host/uos: the timer, IPIs, console and device
 * interrupts, all delivered as pending guest vectors in the thread state page.
 */
#define pr_fmt(fmt) "irq: " fmt

#include <linux/hardirq.h>
#include <linux/interrupt.h>
#include <linux/irq.h>
#include <linux/irqchip.h>
#include <linux/irqdesc.h>
#include <linux/mm.h>
#include <linux/sched/signal.h>
#include <linux/slab.h>
#include <linux/tick.h>
#include <linux/types.h>

#include <asm/host_call.h>
#include <asm/host_irq.h>
#include <asm/irq.h>
#include <asm/irq_regs.h>
#include <asm/irqflags.h>
#include <asm/processor.h>

#include <gflux/uos/event.h>

extern int gflux_timer_irq;

#ifdef CONFIG_SMP
static void handle_ipi(struct pt_regs *regs);
#endif

static irqreturn_t ipi_handler(int irq, void *dev_id)
{
#ifdef CONFIG_SMP
	handle_ipi(get_irq_regs());
#endif
	return IRQ_HANDLED;
}

static struct irq_chip gflux_ipi_irq_chip;
static struct irq_desc *gflux_ipi_desc;

int gflux_ipi_init(void)
{
	int ret;

	ret = request_irq(GFLUX_IRQ_IPI, ipi_handler,
			  IRQF_PERCPU | IRQF_NO_THREAD | IRQF_NO_SUSPEND | IRQF_NO_DEBUG,
			  "gflux_ipi",
			  NULL);
	if (ret < 0) {
		pr_err("failed to register IPI irq %d\n", ret);
		return ret;
	}

	return 0;
}

void init_IRQ(void)
{
#ifdef CONFIG_SPARSE_IRQ
	/* Reserve only the fixed IPI number. Other descriptors are created by
	 * timer/device admission; NR_IRQS remains the numbering capacity.
	 */
	if (irq_alloc_desc_at(GFLUX_IRQ_IPI, NUMA_NO_NODE) < 0)
		panic("cannot allocate gflux IPI descriptor");
#endif
	gflux_ipi_desc = irq_to_desc(GFLUX_IRQ_IPI);
	BUG_ON(!gflux_ipi_desc);
	gflux_ipi_irq_chip = dummy_irq_chip;
	gflux_ipi_irq_chip.name = "gflux-ipi";
	/* IPIs target explicit CPUs. A shared simple-IRQ descriptor needlessly
	 * serializes receivers and bounces its lock/status cacheline. Keep the
	 * generic per-CPU accounting/action/trace path without that shared lock.
	 * IRQF_NO_DEBUG excludes the shared-line spurious IRQ detector, whose
	 * global counters are also inappropriate for concurrent per-CPU IPIs.
	 */
	irq_set_chip_and_handler(GFLUX_IRQ_IPI, &gflux_ipi_irq_chip,
				 handle_percpu_irq);

	pr_info("irqs initialized\n");
}

#ifdef CONFIG_SMP
static void send_ipi(int to, int vector)
{
	BUG_ON(vector < 0 || vector >= GFLUX_IPI_NR);
	BUG_ON(gflux_abi_post(to, GFLUX_EVENT_IPI_BASE + vector));
}

void arch_smp_send_reschedule(int cpu)
{
	send_ipi(cpu, GFLUX_IPI_RESCHED);
}

void arch_send_call_function_single_ipi(int cpu)
{
	send_ipi(cpu, GFLUX_IPI_CALLFUNC);
}

void arch_send_call_function_ipi_mask(const struct cpumask *mask)
{
	int cpu;

	for_each_cpu(cpu, mask)
		send_ipi(cpu, GFLUX_IPI_CALLFUNC);
}

void gflux_tick_broadcast(int cpu)
{
	send_ipi(cpu, GFLUX_IPI_TICKBC);
}

void gflux_shutdown(int cpu)
{
	send_ipi(cpu, GFLUX_IPI_SHUTDOWN);
}

static void handle_ipi(struct pt_regs *regs)
{
	unsigned long irq_vector = regs->irq_vector;
	unsigned long vec = irq_vector - GFLUX_EVENT_IPI_BASE;

	switch (vec) {
	case GFLUX_IPI_RESCHED:
		scheduler_ipi();
		break;
	case GFLUX_IPI_CALLFUNC:
		generic_smp_call_function_interrupt();
		break;
	case GFLUX_IPI_TICKBC:
		tick_receive_broadcast();
		break;
	case GFLUX_IPI_SHUTDOWN:
		gflux_cpu_exit();
		break;
	default:
		pr_err("Unknown IPI vector: %lu\n", vec);
		break;
	}
}
#endif /* CONFIG_SMP */

static void do_irq(struct pt_regs *regs, struct irq_desc *desc)
{
	struct pt_regs *old_regs;

	irq_enter_rcu();
	old_regs = set_irq_regs(regs);
	handle_irq_desc(desc);
	set_irq_regs(old_regs);
	irq_exit_rcu();
}

/* Run the pending guest vector as a hardware interrupt of the context in regs. */
void gflux_dispatch_vector(struct pt_regs *regs, unsigned int vector)
{
	unsigned long saved_irq_vector = regs->irq_vector;

	regs->irq_vector = vector;
	if (vector == GFLUX_EVENT_TIMER) {
		do_irq(regs, gflux_timer_desc);
	} else if (vector == GFLUX_EVENT_CONSOLE && gflux_console_irq >= 0) {
		do_irq(regs, irq_to_desc(gflux_console_irq));
	} else if (vector >= GFLUX_EVENT_DEVICE_BASE &&
		   vector < GFLUX_EVENT_DEVICE_BASE + GFLUX_EVENT_DEVICE_COUNT) {
		struct pt_regs *old_regs;

		irq_enter_rcu();
		old_regs = set_irq_regs(regs);
#ifdef CONFIG_PCI_MSI
		gflux_handle_device_irq(vector - GFLUX_EVENT_DEVICE_BASE);
#endif
		set_irq_regs(old_regs);
		irq_exit_rcu();
	} else if (vector >= GFLUX_EVENT_IPI_BASE &&
		   vector < GFLUX_EVENT_IPI_BASE + GFLUX_IPI_NR) {
		do_irq(regs, gflux_ipi_desc);
	} else {
		pr_err("unknown guest event vector: %u\n", vector);
	}
	regs->irq_vector = saved_irq_vector;
}
