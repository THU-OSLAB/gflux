// SPDX-License-Identifier: GPL-2.0
#include <linux/init.h>
#include <linux/numa.h>

#ifdef CONFIG_USE_PERCPU_NUMA_NODE_ID
extern int gflux_early_cpu_to_node(int cpu);

int __init early_cpu_to_node(int cpu)
{
	return gflux_early_cpu_to_node(cpu);
}
#endif
