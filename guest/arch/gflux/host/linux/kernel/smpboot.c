#include <asm/host_call.h>
#include <asm/switcher.h>
#include <linux/sched.h>
#include <linux/sched/task_stack.h>
#include <linux/mm.h>
#include <linux/percpu.h>
#include <linux/cpu.h>
#include <asm/numa.h>
#include <asm/processor.h>
#include <asm/smp.h>

DEFINE_PER_CPU_SHARED_ALIGNED(struct completion, cpu_running);
DECLARE_EARLY_PER_CPU(bool, boot_flag);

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
	per_cpu(tls_pcpu.irq_stack_top, cpu) = irq_stack_top(idle);

	/* wake up AP pthreads */
	smp_store_release(&early_per_cpu(boot_flag, cpu), true);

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
 * gflux_start_kernel() registered CPU 0's state page before the kernel had a
 * per-CPU area, and the host module rejects a second registration. Once the
 * area exists, this CPU only needs its GS base.
 */
void gflux_host_boot_cpu_init(int cpu)
{
	wrgsbase(per_cpu_offset(cpu));
}

/*
 * C entry point for a secondary processor.
 */
void start_secondary(int cpu)
{
	struct mm_struct *mm = &init_mm;

	wrgsbase(per_cpu_offset(cpu));
	/* This host thread entered from the host process with its TLS in FS. */
	this_cpu_write(tls_pcpu.host_fsbase, rdfsbase());
	gflux_thread_state_attach(cpu);
	gflux_thread_state_init(cpu);

	BUG_ON(cpu != smp_processor_id());

	/* All kernel threads share the same mm context.  */
	mmgrab(mm);
	current->active_mm = mm;

	notify_cpu_starting(cpu);

	numa_add_cpu(cpu);
	set_cpu_online(cpu, true);

	complete(per_cpu_ptr(&cpu_running, cpu));

	/*
     * Disable preemption before enabling interrupts, so we don't try to
     * schedule a CPU that hasn't actually started yet.
     */
	local_irq_enable();

	cpu_startup_entry(CPUHP_AP_ONLINE_IDLE);
}
