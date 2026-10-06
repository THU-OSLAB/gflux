// SPDX-License-Identifier: GPL-2.0
/* Included by topology.c: no production exports just for private-state tests. */
static int __init cache_topology_selftest(void)
{
	unsigned int cpu, other, groups = 0, fallback = 0;

	for_each_online_cpu(cpu) {
		const struct cpumask *mask = cache_mask(cpu);
		struct cache_cpu *local = per_cpu_ptr(&cache_cpus, cpu);

		BUG_ON(!cpumask_test_cpu(cpu, mask));
		BUG_ON(!cpumask_subset(mask, cpu_possible_mask));
		if (cpumask_first(mask) == cpu)
			groups++;
		if (!local->identity.level)
			fallback++;
		for_each_online_cpu(other) {
			struct cache_cpu *remote = per_cpu_ptr(&cache_cpus, other);
			bool expected = cpu == other ||
				(cpu_to_node(cpu) == cpu_to_node(other) &&
				 gflux_cache_same(local->identity, remote->identity));

			BUG_ON(cpumask_test_cpu(other, mask) != expected);
			BUG_ON(cpumask_test_cpu(other, mask) !=
			       cpumask_test_cpu(cpu, cache_mask(other)));
		}
	}
	pr_info("gflux cache topology test passed: cpus=%u groups=%u fallback=%u symmetric=1 node_scoped=1\n",
		num_online_cpus(), groups, fallback);
	return 0;
}
late_initcall(cache_topology_selftest);
