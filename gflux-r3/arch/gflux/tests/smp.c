// SPDX-License-Identifier: GPL-2.0
#include <linux/init.h>
#include <linux/irq.h>
#include <linux/sched.h>
#include <linux/sched/task_stack.h>
#include <linux/smp.h>
#include <asm/platform.h>
#include <asm/irq.h>
struct gflux_smp_probe {
	unsigned int expected;
	unsigned int completed;
};

static void gflux_smp_probe(void *argument)
{
	struct gflux_smp_probe *probe = argument;
	unsigned long sp = (unsigned long)&probe;

	BUG_ON(raw_smp_processor_id() != probe->expected || !irqs_disabled());
	BUG_ON(task_cpu(current) != probe->expected);
	BUG_ON(sp < (unsigned long)task_stack_page(current) ||
	       sp >= task_stack_top(current));
	probe->completed++;
}

static int __init gflux_smp_selftest(void)
{
	struct gflux_smp_probe probe = { };
	unsigned int cpu, round;
	u64 ticks;

	BUG_ON(!irqd_is_per_cpu(irq_get_irq_data(GFLUX_IRQ_IPI)));
	migrate_disable();
	ticks = now_tsc();
	for (round = 0; round < 32; round++) {
		for_each_online_cpu(cpu) {
			probe.expected = cpu;
			BUG_ON(smp_call_function_single(cpu, gflux_smp_probe, &probe, 1));
		}
	}
	ticks = now_tsc() - ticks;
	migrate_enable();
	BUG_ON(probe.completed != 32 * num_online_cpus());
	pr_info("gflux Linux SMP test passed: cpus=%u callbacks=%u percpu=1 task_stack=1 irqoff=1 irq_percpu=1 callback_ticks=%llu\n",
		num_online_cpus(), probe.completed, ticks / probe.completed);
	return 0;
}
late_initcall(gflux_smp_selftest);
