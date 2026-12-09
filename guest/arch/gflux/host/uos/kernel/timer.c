// SPDX-License-Identifier: GPL-2.0-only
#define pr_fmt(fmt) "timer: " fmt

#include <linux/spinlock.h>
#include <linux/time.h>
#include <linux/clocksource.h>
#include <linux/clockchips.h>
#include <linux/cpu.h>
#include <linux/jiffies.h>
#include <linux/module.h>
#include <linux/init.h>
#include <linux/printk.h>
#include <linux/interrupt.h>
#include <linux/irq.h>
#include <linux/irqdesc.h>
#include <linux/tick.h>

#include <asm/host_irq.h>
#include <asm/platform.h>
#include <asm/ptrace.h>
#include <asm/irq.h>
#include <asm/irqflags.h>
#include <asm/host_call.h>
#include <asm/time.h>

#include <gflux/uos/timer.h>

static int gflux_timer_irq;
struct irq_desc *gflux_timer_desc;
static DEFINE_PER_CPU_SHARED_ALIGNED(struct gflux_timer_state, timer_state);
static DEFINE_PER_CPU(bool, timer_logged);

static int gflux_clock_next_event(unsigned long delta,
				  struct clock_event_device *ce)
{
	u32 low, high;
	u64 now;

	/* clockevents already converted the interval to TSC ticks. */
	asm volatile("lfence; rdtsc" : "=a"(low), "=d"(high) : : "memory");
	now = ((u64)high << 32) | low;
	return gflux_timer_arm(this_cpu_ptr(&timer_state), now, delta) ? 0 : -ETIME;
}

static int gflux_clock_shutdown(struct clock_event_device *ce)
{
	gflux_timer_arm(this_cpu_ptr(&timer_state), 0, 0);
	return 0;
}

static void gflux_clock_broadcast(const struct cpumask *mask)
{
#ifdef CONFIG_SMP
	int cpu;

	for_each_cpu(cpu, mask) {
		gflux_tick_broadcast(cpu);
	}
#endif
}

static DEFINE_PER_CPU(struct clock_event_device, gflux_clock_event) = {
	.name = "gflux-lapic",
	.features = CLOCK_EVT_FEAT_ONESHOT,
	.rating = 499,
	.set_next_event = gflux_clock_next_event,
	.set_state_shutdown = gflux_clock_shutdown,
	.broadcast = gflux_clock_broadcast,
};

static int gflux_timer_starting_cpu(unsigned int cpu)
{
	struct clock_event_device *ce = per_cpu_ptr(&gflux_clock_event, cpu);
	/* The host resolves this CPU from the current guest CPU binding; no timer handle. */
	if (WARN_ON(cpu != smp_processor_id()))
		return -EINVAL;
	if (WARN_ON(gflux_abi_syscall1(GFLUX_HOST_SYSCALL_TIMER_REGISTER,
				   (unsigned long)this_cpu_ptr(&timer_state))))
		return -EINVAL;
	ce->cpumask = cpumask_of(cpu);
	ce->irq = gflux_timer_irq;

	/* One microsecond programming floor, not a delivery-latency promise:
	 * the local LAPIC service interval and interrupt path still bound delivery.
	 */
	if (WARN_ON(!gflux_tsc_hz || gflux_tsc_hz > U32_MAX))
		return -EINVAL;
	clockevents_config_and_register(ce, gflux_tsc_hz,
				       DIV_ROUND_UP_ULL(gflux_tsc_hz, USEC_PER_SEC),
				       0x7fffffff);

	enable_percpu_irq(gflux_timer_irq,
			  irq_get_trigger_type(gflux_timer_irq));
	return 0;
}

static int gflux_timer_dying_cpu(unsigned int cpu)
{
	gflux_timer_arm(this_cpu_ptr(&timer_state), 0, 0);
	disable_percpu_irq(gflux_timer_irq);
	return 0;
}

static irqreturn_t gflux_timer_interrupt(int irq, void *dev_id)
{
	struct clock_event_device *dev = this_cpu_ptr(&gflux_clock_event);

	/*
	 * Claim this delivery before the event handler optionally arms its next
	 * event. A stale delivery after cancel/rearm cannot clear a newer
	 * unexpired deadline. No privilege transition is needed for this CAS.
	 */
	if (!gflux_timer_claim(this_cpu_ptr(&timer_state)))
		return IRQ_HANDLED;
	if (!this_cpu_read(timer_logged)) {
		this_cpu_write(timer_logged, true);
		pr_info("gflux shared timer delivery: cpu=%u arm_claim_host_calls=0\n",
			smp_processor_id());
	}

	dev->event_handler(dev);

	return IRQ_HANDLED;
}

int __init gflux_host_timer_init(void)
{
	int ret = 0;

	gflux_timer_irq = irq_alloc_desc(NUMA_NO_NODE);
	if (gflux_timer_irq < 0) {
		pr_err("failed to allocate timer irq %d\n",
			  gflux_timer_irq);
		return gflux_timer_irq;
	}
	ret = irq_set_percpu_devid(gflux_timer_irq);
	if (ret)
		goto out_free_desc;
	irq_set_chip_and_handler(gflux_timer_irq, &dummy_irq_chip,
				 handle_percpu_irq);

	ret = request_percpu_irq(gflux_timer_irq, gflux_timer_interrupt,
				 "gflux-lapic", &gflux_clock_event);
	if (ret) {
		pr_err("failed to register timer irq %d\n", ret);
		goto out_free_desc;
	}

	gflux_timer_desc = irq_to_desc(gflux_timer_irq);
	ret = cpuhp_setup_state(CPUHP_AP_CLINT_TIMER_STARTING,
				"clockevents/gflux/timer:starting",
				gflux_timer_starting_cpu,
				gflux_timer_dying_cpu);
	if (ret) {
		pr_err("cpuhp setup state failed %d\n", ret);
		goto out_free_irq;
	}

	pr_info("timer initialized\n");

	return 0;
out_free_irq:
	gflux_timer_desc = NULL;
	free_percpu_irq(gflux_timer_irq, &gflux_clock_event);
out_free_desc:
	irq_free_desc(gflux_timer_irq);
	pr_err("failed to init timer\n");
	return ret;
}
