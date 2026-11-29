// SPDX-License-Identifier: GPL-2.0
#include <linux/reboot.h>
#include <linux/cpumask.h>

#include <asm/current.h>
#include <asm/smp.h>
#include <asm/platform.h>

static atomic_t shutdown_cpu = ATOMIC_INIT(-1);
static bool shutdown_cpu_done[NR_CPUS];
static bool shutdown_release;

void gflux_cpu_exit(void)
{
	local_irq_disable();
	WRITE_ONCE(shutdown_cpu_done[smp_processor_id()], true);
	while (!smp_load_acquire(&shutdown_release))
		cpu_relax();
	/* The host retires this CPU's timer and execution binding. */
	gflux_cpu_stop(0);
}

void machine_halt(void)
{
	int cpu = smp_processor_id();
	int i;

	pr_warn("gflux: shutting down\n");
	if (atomic_cmpxchg(&shutdown_cpu, -1, cpu) != -1)
		gflux_cpu_exit();

	local_irq_disable();
#ifdef CONFIG_SMP
	for_each_online_cpu(i)
		if (i != cpu)
			gflux_shutdown(i);
#endif
	WRITE_ONCE(shutdown_cpu_done[cpu], true);
	for_each_online_cpu(i)
		while (!READ_ONCE(shutdown_cpu_done[i]))
			cpu_relax();
	smp_store_release(&shutdown_release, true);
	gflux_cpu_stop(0);
}

void machine_power_off(void)
{
	machine_halt();
}

void machine_restart(char *unused)
{
	machine_halt();
}
