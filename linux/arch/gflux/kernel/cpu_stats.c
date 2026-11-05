// SPDX-License-Identifier: GPL-2.0
/* Read-only r0cpu evidence, collected outside the dataplane. */
#include <linux/init.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/smp.h>
#include <asm/r0_call.h>
#include <uapi/gflux/cpu_stats.h>

struct cpu_stats_sample {
	struct gflux_cpu_stats state;
	long error;
};

static void sample_cpu(void *data)
{
	struct cpu_stats_sample *sample = data;

	sample->error = gflux_abi_syscall2(GFLUX_R0_SYSCALL_CPU_STATS,
		(unsigned long)&sample->state, sizeof(sample->state));
}

static int cpu_stats_show(struct seq_file *seq, void *unused)
{
	int cpu;

	seq_puts(seq, "r3cpu r0cpu instance_id handoffs preemptions halts\n");
	for_each_online_cpu(cpu) {
		struct cpu_stats_sample sample = {};
		int ret = smp_call_function_single(cpu, sample_cpu, &sample, 1);

		if (ret || sample.error)
			return ret ? ret : sample.error;
		seq_printf(seq, "%d %llu %llu %llu %llu %llu\n", cpu,
			sample.state.r0cpu, sample.state.instance_id, sample.state.handoffs,
			sample.state.preemptions, sample.state.halts);
	}
	return 0;
}

static int __init cpu_stats_init(void)
{
	return proc_create_single("gflux_cpu_stats", 0400, NULL, cpu_stats_show) ? 0 : -ENOMEM;
}
device_initcall(cpu_stats_init);
