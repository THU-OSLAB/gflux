#include <linux/completion.h>
#include <linux/reboot.h>
#include <linux/cpumask.h>
#include <linux/tick.h>
#include <linux/syscalls.h>
#include <linux/compiler.h>
#include <asm/current.h>
#include <asm/smp.h>
#include <asm/host_dev.h>
#include <asm/host_ops.h>
#include <asm/switcher.h>

static atomic_t shutdown_cpu = ATOMIC_INIT(-1);
static bool shutdown_cpu_done[NR_CPUS] = { false };

static __always_inline __noreturn void gflux_thread_longjmp_exit(int cpu)
{
	gflux_host_code_enter();
	gflux_ops->thread_longjmp(cpu);
	unreachable();
}

void gflux_cpu_exit(void)
{
	int cpu = smp_processor_id();

	local_irq_disable();

#ifdef CONFIG_RING2
	/* Leave before the leader can close the shared mm. */
	gflux_ring2_leave();
#endif
	WRITE_ONCE(shutdown_cpu_done[cpu], true);

	/* just exit and wait the leader */
	gflux_thread_longjmp_exit(cpu);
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

#ifdef CONFIG_RING2
	/* An early halt may bypass the normal wait-status path. */
	gflux_ring2_leave();
#endif
	gflux_host_dev_exit();

	gflux_thread_longjmp_exit(cpu);
}

void machine_power_off(void)
{
	machine_halt();
}

void machine_restart(char *unused)
{
	machine_halt();
}
