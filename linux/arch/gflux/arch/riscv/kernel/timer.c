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
#include <asm/timer.h>
#include <asm/ptrace.h>
#include <asm/uintr.h>
#include <asm/irqflags.h>

int uintr_timer_irq;

struct uintr_timer {
	/* Shared per-CPU state survives projected address-space switches. */
	u64 deadline;
	char name[64];
	struct clock_event_device ce;
};

static int uintr_clock_next_event(unsigned long delta,
				  struct clock_event_device *ce)
{
	struct uintr_timer *timer = container_of(ce, struct uintr_timer, ce);

	timer->deadline = flux_riscv_read_time() + delta;
	flux_riscv_timer_arm(timer->deadline);
	return 0;
}

static int uintr_clock_shutdown(struct clock_event_device *ce)
{
	struct uintr_timer *timer = container_of(ce, struct uintr_timer, ce);

	flux_riscv_timer_stop();
	timer->deadline = 0;
	return 0;
}

static void uintr_clock_broadcast(const struct cpumask *mask)
{
#ifdef CONFIG_SMP
	int cpu;

	for_each_cpu(cpu, mask)
		flux_tick_broadcast(cpu);
#endif
}

static DEFINE_PER_CPU(struct uintr_timer, uintr_timer) = {
	.ce = {
		.name = "uintr_timer",
		.features = CLOCK_EVT_FEAT_ONESHOT,
		.rating = 499,
		.set_next_event = uintr_clock_next_event,
		.set_state_shutdown = uintr_clock_shutdown,
		.broadcast = uintr_clock_broadcast,
	},
};

static int uintr_timer_starting_cpu(unsigned int cpu)
{
	struct uintr_timer *timer = per_cpu_ptr(&uintr_timer, cpu);
	struct clock_event_device *ce = &timer->ce;
	unsigned long min_delta = DIV_ROUND_UP(flux_riscv_timebase, 20000);

	snprintf(timer->name, sizeof(timer->name), "uintr_timer%d", cpu);
	flux_riscv_timer_stop();
	timer->deadline = 0;

	ce->name = timer->name;
	ce->cpumask = cpumask_of(cpu);
	ce->irq = uintr_timer_irq;

	/* clockevents supplies deltas in the same ticks as UTIME/UTIMER. */
	clockevents_config_and_register(ce, flux_riscv_timebase,
					max(1UL, min_delta), 0x7fffffff);

	enable_percpu_irq(uintr_timer_irq,
			  irq_get_trigger_type(uintr_timer_irq));
	return 0;
}

static int uintr_timer_dying_cpu(unsigned int cpu)
{
	struct uintr_timer *timer = per_cpu_ptr(&uintr_timer, cpu);

	/* Mask the source before this CPU stops consuming its user interrupts. */
	uintr_clock_shutdown(&timer->ce);
	disable_percpu_irq(uintr_timer_irq);
	return 0;
}

static irqreturn_t uintr_timer_interrupt(int irq, void *dev_id)
{
	struct uintr_timer *timer = this_cpu_ptr(&uintr_timer);

	/* A retried delivery must not consume a later deadline. */
	if (!timer->deadline ||
	    (s64)(flux_riscv_read_time() - timer->deadline) < 0)
		return IRQ_HANDLED;
	timer->deadline = 0;

	timer->ce.event_handler(&timer->ce);

	return IRQ_HANDLED;
}

int __init uintr_timer_init(void)
{
	int ret;

	uintr_timer_irq = irq_alloc_desc(NUMA_NO_NODE);
	if (uintr_timer_irq < 0) {
		pr_err("failed to allocate uintr timer irq %d\n",
			   uintr_timer_irq);
		return uintr_timer_irq;
	}
	ret = irq_set_percpu_devid(uintr_timer_irq);
	if (ret)
		goto out_free_desc;
	irq_set_chip_and_handler(uintr_timer_irq, &dummy_irq_chip,
				 handle_percpu_irq);

	ret = request_percpu_irq(uintr_timer_irq, uintr_timer_interrupt,
				 "uintr-timer", &uintr_timer);
	if (ret) {
		pr_err("failed to register uintr timer irq %d\n", ret);
		goto out_free_desc;
	}

	ret = cpuhp_setup_state(CPUHP_AP_CLINT_TIMER_STARTING,
				"clockevents/flux/timer:starting",
				uintr_timer_starting_cpu,
				uintr_timer_dying_cpu);
	if (ret) {
		pr_err("cpuhp setup state failed %d\n", ret);
		goto out_free_irq;
	}

	pr_info("timer initialized\n");

	return 0;
out_free_irq:
	free_percpu_irq(uintr_timer_irq, &uintr_timer);
out_free_desc:
	irq_free_desc(uintr_timer_irq);
	pr_err("failed to init timer\n");
	return ret;
}

void flux_cpu_clock_init(int cpu)
{
	/* CPU hotplug invokes uintr_timer_starting_cpu after IRQ setup. */
}
