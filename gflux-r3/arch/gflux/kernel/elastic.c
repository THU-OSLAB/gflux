// SPDX-License-Identifier: GPL-2.0
/* Read-only home-CPU evidence, collected outside the dataplane. */
#include <linux/init.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/sched/cputime.h>
#include <linux/smp.h>
#include <asm/r0_call.h>
#include <asm/core.h>
#include <uapi/gflux/core.h>
#include "sched.h"

bool gflux_core_has_other_work(void)
{
	return READ_ONCE(this_rq()->nr_running) > 1;
}

struct core_sample {
	struct gflux_core_state state;
	long error;
};

static void sample_cpu(void *data)
{
	struct core_sample *sample = data;

	sample->error = gflux_r0_syscall2(GFLUX_R0_SYSCALL_CPU_STATE,
		(unsigned long)&sample->state, sizeof(sample->state));
}

static int core_state_show(struct seq_file *seq, void *unused)
{
	int cpu;

	seq_puts(seq, "logical_cpu home_cpu instance handoffs preemptions halts\n");
	for_each_online_cpu(cpu) {
		struct core_sample sample = {};
		int ret = smp_call_function_single(cpu, sample_cpu, &sample, 1);

		if (ret || sample.error)
			return ret ? ret : sample.error;
		seq_printf(seq, "%d %llu %llu %llu %llu %llu\n", cpu,
			sample.state.cpu, sample.state.instance, sample.state.handoffs,
			sample.state.preemptions, sample.state.halts);
	}
	return 0;
}

static int __init core_state_init(void)
{
	return proc_create_single("gflux_core_state", 0400, NULL, core_state_show) ? 0 : -ENOMEM;
}
device_initcall(core_state_init);
