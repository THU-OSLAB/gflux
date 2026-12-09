#include <linux/cpu.h>
#include <linux/init.h>
#include <linux/mm.h>
#include <linux/percpu.h>
#include <linux/sched.h>
#include <linux/sched/task_stack.h>

#include <asm/processor.h>
#include <asm/platform.h>
#include <asm/host_topology.h>
#include <asm/numa.h>
#include <asm/smp.h>
#include <asm/switcher.h>

DEFINE_PER_CPU_SHARED_ALIGNED(struct completion, cpu_running);
/* The host launches each leased CPU at gflux_entry. An AP touches no Linux stack
 * or per-CPU data until __cpu_up publishes this idle-stack pointer. */
/* Keep the wait words resident even if maxcpus leaves an AP unstarted. */
unsigned long gflux_secondary_stack[NR_CPUS] __read_mostly;

void __init smp_prepare_cpus(unsigned int max_cpus)
{
	int cpu;

	if (gflux_ipi_init())
		panic("gflux: failed to initialize IPIs\n");

	cpu = smp_processor_id();
	numa_store_cpu_info(cpu);
	numa_add_cpu(cpu);
	gflux_topology_init();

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

/* Bind and register the boot CPU's state page once its per-CPU area exists. */
void gflux_host_boot_cpu_init(int cpu)
{
	wrgsbase(per_cpu_offset(cpu));
	gflux_thread_state_attach(cpu);
	gflux_thread_state_init(cpu);
}

/*
 * C entry point for a secondary processor.
 */
void start_secondary(int cpu)
{
	struct mm_struct *mm = &init_mm;

	/* Assembly has bound the guest page-table root, idle stack, and this CPU's GS. */
	gflux_thread_state_attach(raw_smp_processor_id());
	gflux_thread_state_init(raw_smp_processor_id());

	BUG_ON(cpu != smp_processor_id());
	BUG_ON(current != idle_task(cpu));
	BUG_ON(!irqs_disabled());

	/* All kernel threads share the same mm context.  */
	mmgrab(mm);
	current->active_mm = mm;

	gflux_topology_cpu_init(cpu);
	notify_cpu_starting(cpu);

	numa_add_cpu(cpu);
	set_cpu_online(cpu, true);
	pr_info("gflux Linux CPU%u online: idle_stack=1 percpu=1\n", cpu);

	complete(per_cpu_ptr(&cpu_running, cpu));

	/* init_idle() installs PREEMPT_DISABLED before publishing the stack.
	 * With PREEMPT_COUNT=n that value and preempt_count() are both zero.
	 */
	BUG_ON(IS_ENABLED(CONFIG_PREEMPT_COUNT) && !preempt_count());
	local_irq_enable();

	cpu_startup_entry(CPUHP_AP_ONLINE_IDLE);
}
