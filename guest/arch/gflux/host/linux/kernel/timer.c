// SPDX-License-Identifier: GPL-2.0-only
#define pr_fmt(fmt) KBUILD_MODNAME ": " fmt

#include <linux/spinlock.h>
#include <linux/time.h>
#include <linux/clocksource.h>
#include <linux/clockchips.h>
#include <linux/cpu.h>
#include <linux/jiffies.h>
#include <linux/module.h>
#include <linux/init.h>
#include <linux/interrupt.h>
#include <linux/irq.h>
#include <linux/tick.h>
#include <asm/host_ops.h>
#include <asm/ptrace.h>
#include <asm/irq.h>
#include <asm/irqflags.h>

int gflux_timer_irq;

struct irq_timer {
	int cpu;
	void *handle;
	char name[64];
	struct clock_event_device *ce;
};

static int irq_clock_next_event(unsigned long delta,
				  struct clock_event_device *ce)
{
	struct irq_timer *timer =
		container_of((char (*)[64])ce->name, struct irq_timer, name);

	return gflux_ops_timer_set_oneshot(timer->handle, delta);
}

static int irq_clock_shutdown(struct clock_event_device *ce)
{
	struct irq_timer *timer =
		container_of((char (*)[64])ce->name, struct irq_timer, name);

	return gflux_ops_timer_set_oneshot(timer->handle, 0);
}

static void irq_clock_broadcast(const struct cpumask *mask)
{
#ifdef CONFIG_SMP
	int cpu;

	for_each_cpu(cpu, mask) {
		gflux_tick_broadcast(cpu);
	}
#endif
}

static DEFINE_PER_CPU(struct irq_timer, irq_timer);

static DEFINE_PER_CPU(struct clock_event_device, irq_clock_event) = {
	.name = "irq_timer",
	.features = CLOCK_EVT_FEAT_ONESHOT,
	.rating = 499,
	.set_next_event = irq_clock_next_event,
	.set_state_shutdown = irq_clock_shutdown,
	.broadcast = irq_clock_broadcast,
};

static int irq_timer_starting_cpu(unsigned int cpu)
{
	struct clock_event_device *ce = per_cpu_ptr(&irq_clock_event, cpu);
	struct irq_timer *timer = per_cpu_ptr(&irq_timer, cpu);
	struct gflux_timer_args args;

	snprintf(timer->name, sizeof(timer->name), "irq_timer%d", cpu);
	timer->ce = ce;
	timer->cpu = cpu;
	args.cpu = cpu;
	args.oneshot = 1; /* support periodic ? */
	timer->handle = gflux_ops_timer_alloc(&args);
	if (!timer->handle) {
		gflux_debug("failed to allocate timer\n");
		return -ENODEV;
	}

	/* hack: ce->name implies the address of irq_timer! */
	ce->name = timer->name;
	ce->cpumask = cpumask_of(cpu);
	ce->irq = gflux_timer_irq;

	clockevents_config_and_register(ce, NSEC_PER_SEC, 50000, 0x7fffffff);

	enable_percpu_irq(gflux_timer_irq,
			  irq_get_trigger_type(gflux_timer_irq));
	return 0;
}

static int irq_timer_dying_cpu(unsigned int cpu)
{
	disable_percpu_irq(gflux_timer_irq);
	return 0;
}

static irqreturn_t gflux_timer_interrupt(int irq, void *dev_id)
{
	struct clock_event_device *dev = this_cpu_ptr(&irq_clock_event);
	struct irq_timer *timer = this_cpu_ptr(&irq_timer);

	/*
	 * Claim this delivery before the event handler optionally arms its next
	 * event.  A stale retry returns zero and must not run the handler or clear
	 * the newer deadline.  ULONG_MAX is reserved as the claim operation.
	 */
	if (gflux_ops_timer_set_oneshot(timer->handle, ~0UL) <= 0)
		return IRQ_HANDLED;

	dev->event_handler(dev);

	return IRQ_HANDLED;
}

int __init gflux_timer_irq_init(void)
{
	int ret = 0;

	gflux_timer_irq = irq_alloc_desc(NUMA_NO_NODE);
	if (gflux_timer_irq < 0) {
		gflux_debug("failed to allocate timer irq %d\n",
			  gflux_timer_irq);
		goto out;
	}
	irq_set_percpu_devid(gflux_timer_irq);
	irq_set_chip_and_handler(gflux_timer_irq, &dummy_irq_chip,
				 handle_percpu_irq);

	ret = request_percpu_irq(gflux_timer_irq, gflux_timer_interrupt,
				 "irq-timer", &irq_clock_event);
	if (ret) {
		gflux_debug("failed to register timer irq %d\n", ret);
		goto out;
	}

	ret = cpuhp_setup_state(CPUHP_AP_CLINT_TIMER_STARTING,
				"clockevents/gflux/timer:starting",
				irq_timer_starting_cpu,
				irq_timer_dying_cpu);
	if (ret) {
		gflux_debug("cpuhp setup state failed %d\n", ret);
		goto out_free_irq;
	}

	pr_info("timer initialized\n");

	return 0;
out_free_irq:
	free_percpu_irq(gflux_timer_irq, &irq_clock_event);
out:
	gflux_debug("failed to init timer\n");
	return ret;
}

void gflux_cpu_clock_init(int cpu)
{
}
