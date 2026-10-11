// SPDX-License-Identifier: GPL-2.0
#include <linux/init.h>
#include <linux/irq.h>
#include <linux/hardirq.h>
#include <asm/irq_regs.h>
#include <asm/entry.h>
#include <asm/notify.h>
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

/* Runs inside a real remote call-function hard IRQ. Enable a pending self
 * reschedule IPI while the outer frame, SIMD image and C locals remain live.
 * This exercises nested R0 delegation rather than calling an IRQ C helper.
 */
static void gflux_nested_stack_probe(void *argument)
{
	unsigned int *completed = argument;
	struct pt_regs *outer = current->thread.regs;
	struct pt_regs outer_copy = *outer;
	struct pt_regs syscall_copy = *(struct pt_regs *)task_sys_regs(current);
	volatile u64 canary[16];
	unsigned long fsbase = rdfsbase();
	unsigned long sequence = this_cpu_read(gflux_async_sequence);
	unsigned int depth = hardirq_count(), cpu = raw_smp_processor_id();
	u32 mxcsr, probe_mxcsr = 0x5f80, after_mxcsr;
	u64 tag = 0x13579bdf2468ace0ULL, after_tag;
	unsigned int i;

	if (unlikely(!in_hardirq() || !irqs_disabled() || get_irq_regs() != outer))
		pr_err("gflux nested IRQ mismatch: instance=%lu cpu=%u hardirq=%lu flags=%lu irq_regs=%px thread_regs=%px task=%px\n",
		       gflux_instance_id, cpu, hardirq_count(), arch_local_save_flags(),
		       get_irq_regs(), outer, current);
	BUG_ON(!in_hardirq());
	BUG_ON(!irqs_disabled());
	BUG_ON(get_irq_regs() != outer);
	BUG_ON((unsigned long)&canary <= (unsigned long)task_stack_page(current) + THREAD_SIZE / 2);
	for (i = 0; i < ARRAY_SIZE(canary); i++)
		canary[i] = tag + i;
	BUG_ON(gflux_notify_send(cpu, GFLUX_NOTIFY_IPI_BASE + GFLUX_IPI_RESCHED));
	asm volatile("stmxcsr %0; ldmxcsr %1; movq %2, %%xmm0"
		: "=m"(mxcsr) : "m"(probe_mxcsr), "r"(tag) : "memory");
	wrfsbase(0x300000006000UL);
	local_irq_enable();
	local_irq_disable();
	asm volatile("movq %%xmm0, %0; stmxcsr %1; ldmxcsr %2"
		: "=r"(after_tag), "=m"(after_mxcsr) : "m"(mxcsr) : "memory");
	BUG_ON(rdfsbase() != 0x300000006000UL);
	wrfsbase(fsbase);
	BUG_ON(after_tag != tag || after_mxcsr != probe_mxcsr);
	BUG_ON(this_cpu_read(gflux_async_sequence) == sequence || hardirq_count() != depth);
	BUG_ON(current->thread.regs != outer || get_irq_regs() != outer);
	BUG_ON(memcmp(outer, &outer_copy, sizeof(outer_copy)) ||
	       memcmp(task_sys_regs(current), &syscall_copy, sizeof(syscall_copy)));
	for (i = 0; i < ARRAY_SIZE(canary); i++)
		BUG_ON(canary[i] != tag + i);
	(*completed)++;
}

static void gflux_arm_nested_stack_probe(void *argument)
{
	if (in_hardirq())
		gflux_nested_stack_probe(argument);
	else
		gflux_test_resched_callback(gflux_nested_stack_probe, argument);
}

static int __init gflux_smp_selftest(void)
{
	struct gflux_smp_probe probe = { };
	unsigned int cpu, round, nested = 0;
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
	for_each_online_cpu(cpu) {
		if (cpu == smp_processor_id())
			continue;
		for (round = 0; round < 32; round++)
			BUG_ON(smp_call_function_single(cpu, gflux_arm_nested_stack_probe, &nested, 1));
	}
	migrate_enable();
	BUG_ON(probe.completed != 32 * num_online_cpus());
	pr_info("gflux Linux SMP test passed: cpus=%u callbacks=%u percpu=1 task_stack=1 irqoff=1 irq_percpu=1 callback_ticks=%llu\n",
		num_online_cpus(), probe.completed, ticks / probe.completed);
	BUG_ON(nested != 32 * (num_online_cpus() - 1));
	pr_info("gflux shared stack nested IRQ test passed: callbacks=%u canonical_regs=1 outer_regs=1 canary=1 fsbase=1 xmm=1 mxcsr=1 stack_bytes=%lu\n",
		nested, (unsigned long)THREAD_SIZE);
	return 0;
}
late_initcall(gflux_smp_selftest);
