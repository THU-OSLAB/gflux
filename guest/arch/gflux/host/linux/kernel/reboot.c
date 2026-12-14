#include <linux/completion.h>
#include <linux/reboot.h>
#include <linux/cpumask.h>
#include <linux/tick.h>
#include <linux/syscalls.h>
#include <linux/compiler.h>
#include <asm/current.h>
#include <asm/smp.h>
#include <asm/host_dev.h>
#include <asm/file_io.h>
#include <asm/host_entry.h>
#include <asm/switcher.h>

static atomic_t shutdown_cpu = ATOMIC_INIT(-1);
static bool shutdown_cpu_done[NR_CPUS] = { false };

void gflux_cpu_exit(void)
{
	int cpu = smp_processor_id();

	local_irq_disable();

	WRITE_ONCE(shutdown_cpu_done[cpu], true);

	/* just exit and wait the leader */
	gflux_return_to_host(gflux_host_frame[cpu]);
}

void machine_halt(void)
{
	int cpu = smp_processor_id();
	int i;

	pr_warn("gflux: shutting down\n");

	if (atomic_cmpxchg(&shutdown_cpu, -1, cpu) != -1)
		return;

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

	gflux_unmap_tag_hints();
	gflux_host_dev_exit();
	gflux_file_io_exit();

	gflux_return_to_host(gflux_host_frame[cpu]);
}

void machine_power_off(void)
{
	machine_halt();
}

void machine_restart(char *unused)
{
	machine_halt();
}
