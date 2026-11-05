// SPDX-License-Identifier: GPL-2.0
/* Guest-advertised cache groups, consumed only when building sched domains. */
#include <linux/cpu.h>
#include <linux/init.h>
#include <linux/percpu.h>
#include <linux/sched/topology.h>
#include <linux/spinlock.h>

#include <asm/cache_topology.h>
#include <asm/cpuid.h>
#include <asm/topology.h>

struct cache_cpu {
	struct gflux_cache_id identity;
	cpumask_t siblings;
};

static DEFINE_PER_CPU(struct cache_cpu, cache_cpus);
/* Startup publication only: no lock or CPUID on the wakeup/IRQ path. */
static DEFINE_RAW_SPINLOCK(cache_lock);

static void read_cpuid(unsigned int leaf, unsigned int subleaf,
		       struct gflux_cpuid_result *r)
{
	cpuid_count(leaf, subleaf, &r->eax, &r->ebx, &r->ecx, &r->edx);
}

static const struct cpumask *cache_mask(int cpu)
{
	struct cache_cpu *cache = per_cpu_ptr(&cache_cpus, cpu);

	return cache->identity.level ? &cache->siblings : cpumask_of(cpu);
}

static const struct cpumask *node_mask(int cpu)
{
	return cpumask_of_node(cpu_to_node(cpu));
}

static int cache_flags(void)
{
	return SD_SHARE_PKG_RESOURCES;
}

static struct sched_domain_topology_level cache_topology[] = {
	{ .mask = cache_mask, .sd_flags = cache_flags, SD_INIT_NAME(LLC) },
	{ .mask = node_mask, SD_INIT_NAME(NODE) },
	{ NULL, },
};

void gflux_topology_cpu_init(unsigned int cpu)
{
	struct gflux_cache_id identity;
	struct cache_cpu *local = per_cpu_ptr(&cache_cpus, cpu);
	unsigned long flags;
	unsigned int other;

	BUG_ON(cpu != smp_processor_id());
	gflux_cache_discover(read_cpuid, &identity);
	/* Invoked before publishing this CPU online. CPU bringup and domain
	 * rebuilding are serialized by Linux's CPU-hotplug infrastructure.
	 * The lock also serializes AP-to-AP updates of the symmetric masks.
	 */
	raw_spin_lock_irqsave(&cache_lock, flags);
	local->identity = identity;
	cpumask_clear(&local->siblings);
	cpumask_set_cpu(cpu, &local->siblings);
	for_each_possible_cpu(other) {
		struct cache_cpu *remote = per_cpu_ptr(&cache_cpus, other);

		if (cpu_to_node(cpu) != cpu_to_node(other) ||
		    !gflux_cache_same(identity, remote->identity))
			continue;
		cpumask_set_cpu(other, &local->siblings);
		cpumask_set_cpu(cpu, &remote->siblings);
	}
	raw_spin_unlock_irqrestore(&cache_lock, flags);
}

void __init gflux_topology_init(void)
{
	set_sched_topology(cache_topology);
	gflux_topology_cpu_init(smp_processor_id());
}

#ifdef CONFIG_GFLUX_SELFTEST
#include "../../../../tests/libos/topology.c"
#endif
