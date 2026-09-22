#include <linux/sched.h>
#include <linux/sched/task_stack.h>
#include <linux/mm.h>
#include <linux/cpu.h>
#include <asm/numa.h>
#include <asm/platform.h>

DEFINE_PER_CPU_SHARED_ALIGNED(struct completion, cpu_running);
/* R0 launches each leased CPU at gflux_entry. An AP touches no Linux stack
 * or per-CPU data until __cpu_up publishes this idle-stack pointer. */
/* Keep the wait words resident even if maxcpus leaves an AP unstarted. */
unsigned long gflux_secondary_stack[NR_CPUS] __read_mostly;

void smp_prepare_cpus(unsigned int max_cpus)
{
	int cpu;

	if (gflux_ipi_init())
		panic("gflux: failed to initialize IPIs\n");

	cpu = smp_processor_id();
	numa_store_cpu_info(cpu);
	numa_add_cpu(cpu);

	if (!max_cpus)
		return;

	for_each_possible_cpu(cpu) {
		if (cpu == smp_processor_id())
			continue;

		set_cpu_present(cpu, true);
		numa_store_cpu_info(cpu);
		init_completion(per_cpu_ptr(&cpu_running, cpu));
	}
}

int __cpu_up(unsigned int cpu, struct task_struct *idle)
{
	/* set current task for AP */
	per_cpu(tls_pcpu.current_task, cpu) = idle;
	per_cpu(tls_pcpu.stack_top, cpu) = task_stack_top(idle);
	per_cpu(tls_pcpu.uintr_stack_top, cpu) = uintr_stack_top(idle);

	/* Paired with the x86 acquire load in the stackless AP entry. */
	smp_store_release(&gflux_secondary_stack[cpu], task_stack_top(idle));

	/* wait until AP calls smp_callin */
	wait_for_completion_timeout(per_cpu_ptr(&cpu_running, cpu),
				    msecs_to_jiffies(1000));
	if (!cpu_online(cpu)) {
		pr_crit("CPU%u failed to come online\n", cpu);
		return -EIO;
	}
	return 0;
}

/*
 * C entry point for a secondary processor.
 */
void start_secondary(int cpu)
{
	struct mm_struct *mm = &init_mm;

	/* Assembly has bound the native root, idle stack, and this CPU's GS. */
	gflux_rebind_notify();

	BUG_ON(cpu != smp_processor_id());
	BUG_ON(current != idle_task(cpu));
	BUG_ON(!irqs_disabled());

	/* All kernel threads share the same mm context.  */
	mmgrab(mm);
	current->active_mm = mm;

	rcu_cpu_starting(cpu);
	notify_cpu_starting(cpu);

	numa_add_cpu(cpu);
	set_cpu_online(cpu, true);
	pr_info("gflux Linux CPU%u online: idle_stack=1 percpu=1\n", cpu);

	complete(per_cpu_ptr(&cpu_running, cpu));

	/* init_idle() installed PREEMPT_DISABLED before publishing the stack. */
	BUG_ON(!preempt_count());
	local_irq_enable();

	cpu_startup_entry(CPUHP_AP_ONLINE_IDLE);
}

#ifdef CONFIG_GFLUX_SELFTEST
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
	pr_info("gflux Linux SMP test passed: cpus=%u callbacks=%u percpu=1 task_stack=1 irqoff=1 callback_ticks=%llu\n",
		num_online_cpus(), probe.completed, ticks / probe.completed);
	return 0;
}
late_initcall(gflux_smp_selftest);
#endif
