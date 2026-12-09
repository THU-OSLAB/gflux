// SPDX-License-Identifier: GPL-2.0-only
/*
 * NUMA support for the gflux guest, based on the generic arch NUMA code.
 *
 * bootmem registers the guest RAM as one memblock region per node before
 * arch_numa_init() runs. The generic memblk layer starts from an empty node
 * map, so dummy_numa_init() replays the same per-node chunking through
 * numa_add_memblk().
 *
 * Copyright (C) 2015 Cavium Inc.
 * Author: Ganapatrao Kulkarni <gkulkarni@cavium.com>
 */

#define pr_fmt(fmt) "NUMA: " fmt

#include <linux/kernel.h>
#include <linux/memblock.h>
#include <linux/module.h>
#include <linux/numa.h>
#include <linux/numa_memblks.h>
#include <linux/smp.h>
#include <linux/string.h>
#include <linux/topology.h>

#include <asm/current.h>
#include <asm/numa.h>
#include <asm/sections.h>
#include <asm/sparsemem.h>
#include <asm/switcher.h>

static int cpu_to_node_map[NR_CPUS] = { [0 ... NR_CPUS - 1] = NUMA_NO_NODE };

bool numa_off;
static bool gflux_numa_emulation;
static bool gflux_numa_topology;

int gflux_max_nodes = 1;

static int __init gflux_numa_emulation_setup(char *opt)
{
	if (!IS_ENABLED(CONFIG_GFLUX_NUMA_EMULATION))
		return 0;

	return kstrtobool(opt, &gflux_numa_emulation);
}
early_param("gflux_numa_emulation", gflux_numa_emulation_setup);

static __init int numa_parse_early_param(char *opt)
{
	char *node_str, *cpu_str;
	int max_nodes, cpu;

	if (!opt)
		return -EINVAL;

	if (str_has_prefix(opt, "off")) {
		numa_off = true;
		return 0;
	}

	/* example: numa=0,1,2/3/4,5 */
	max_nodes = 0;
	while ((node_str = strsep(&opt, "/")) != NULL) {
		while ((cpu_str = strsep(&node_str, ",")) != NULL) {
			cpu = simple_strtoul(cpu_str, NULL, 10);
			if (cpu < 0 || cpu >= NR_CPUS) {
				pr_err("invalid cpu number %d\n", cpu);
				return -EINVAL;
			}
			early_map_cpu_to_node(cpu, max_nodes);
		}
		++max_nodes;
	}

	gflux_max_nodes = max_nodes;
	gflux_numa_topology = true;

	return 0;
}
early_param("numa", numa_parse_early_param);

cpumask_var_t node_to_cpumask_map[MAX_NUMNODES];
EXPORT_SYMBOL(node_to_cpumask_map);

void numa_add_cpu(unsigned int cpu)
{
	int nid = cpu_to_node(cpu);

	if (nid == NUMA_NO_NODE)
		return;

	cpumask_set_cpu(cpu, node_to_cpumask_map[nid]);
}

/*
 * Allocate node_to_cpumask_map based on number of available nodes
 * Requires node_possible_map to be valid.
 *
 * Note: cpumask_of_node() is not valid until after this is done.
 * (Use CONFIG_DEBUG_PER_CPU_MAPS to check this.)
 */
static void __init setup_node_to_cpumask_map(void)
{
	int node;

	/* setup nr_node_ids if not done yet */
	if (nr_node_ids == MAX_NUMNODES)
		setup_nr_node_ids();

	/* allocate and clear the mapping */
	for (node = 0; node < nr_node_ids; node++) {
		alloc_bootmem_cpumask_var(&node_to_cpumask_map[node]);
		cpumask_clear(node_to_cpumask_map[node]);
	}

	/* cpumask_of_node() will now work */
	pr_debug("Node to cpumask map for %u nodes\n", nr_node_ids);
}

/*
 * Set the cpu to node and mem mapping
 */
void numa_store_cpu_info(unsigned int cpu)
{
	set_cpu_numa_node(cpu, cpu_to_node_map[cpu]);
}

void __init early_map_cpu_to_node(unsigned int cpu, int nid)
{
	/* fallback to node 0 */
	if (nid < 0 || nid >= MAX_NUMNODES || numa_off)
		nid = 0;

	cpu_to_node_map[cpu] = nid;

	/*
	 * We should set the numa node of cpu0 as soon as possible, because it
	 * has already been set up online before. cpu_to_node(0) will soon be
	 * called.
	 */
	if (!cpu)
		set_cpu_numa_node(cpu, nid);
}

unsigned long __per_cpu_offset[NR_CPUS] __read_mostly;
EXPORT_SYMBOL(__per_cpu_offset);

int __init early_cpu_to_node(int cpu)
{
	return cpu_to_node_map[cpu];
}

static int __init pcpu_cpu_distance(unsigned int from, unsigned int to)
{
	return node_distance(early_cpu_to_node(from), early_cpu_to_node(to));
}

void __init setup_per_cpu_areas(void)
{
	unsigned long delta;
	unsigned int cpu;
	int rc = -EINVAL;

	if (pcpu_chosen_fc != PCPU_FC_PAGE) {
		/*
		 * Always reserve area for module percpu variables.  That's
		 * what the legacy allocator did.
		 */
		rc = pcpu_embed_first_chunk(PERCPU_MODULE_RESERVE,
					    PERCPU_DYNAMIC_RESERVE, PAGE_SIZE,
					    pcpu_cpu_distance,
					    early_cpu_to_node);
		if (rc < 0)
			pr_warn("PERCPU: %s allocator failed (%d), falling back to page size\n",
				pcpu_fc_names[pcpu_chosen_fc], rc);
	}

	if (rc < 0)
		rc = pcpu_page_first_chunk(PERCPU_MODULE_RESERVE,
					   early_cpu_to_node);
	if (rc < 0)
		panic("Failed to initialize percpu areas (err=%d).", rc);

	delta = (unsigned long)pcpu_base_addr - (unsigned long)__per_cpu_start;
	for_each_possible_cpu(cpu) {
		__per_cpu_offset[cpu] = delta + pcpu_unit_offsets[cpu];
		per_cpu(this_cpu_off, cpu) = __per_cpu_offset[cpu];
		per_cpu(tls_pcpu.cpu_number, cpu) = cpu;

		if (!cpu)
			gflux_host_boot_cpu_init(cpu);
	}
}

/*
 * Initialize NODE_DATA for a node on the local memory
 */
static void __init setup_node_data(int nid, u64 start_pfn, u64 end_pfn)
{
	if (start_pfn >= end_pfn)
		pr_info("Initmem setup node %d [<memory-less node>]\n", nid);

	alloc_node_data(nid);

	NODE_DATA(nid)->node_id = nid;
	NODE_DATA(nid)->node_start_pfn = start_pfn;
	NODE_DATA(nid)->node_spanned_pages = end_pfn - start_pfn;
}

static int __init numa_register_nodes(void)
{
	int nid;

	/* Check the validity of the memblock/node mapping */
	if (!memblock_validate_numa_coverage(0))
		return -EINVAL;

	/* Finally register nodes. */
	for_each_node_mask(nid, numa_nodes_parsed) {
		unsigned long start_pfn, end_pfn;

		get_pfn_range_for_nid(nid, &start_pfn, &end_pfn);
		setup_node_data(nid, start_pfn, end_pfn);
		node_set_online(nid);
	}

	/* Setup online nodes to actual nodes*/
	node_possible_map = numa_nodes_parsed;

	return 0;
}

static int __init numa_init(int (*init_func)(void))
{
	int ret;

	ret = numa_memblks_init(init_func, /* memblock_force_top_down */ false);
	if (ret < 0)
		goto out_reset_distance;

	if (nodes_empty(numa_nodes_parsed)) {
		pr_info("No NUMA configuration found\n");
		ret = -EINVAL;
		goto out_reset_distance;
	}

	ret = numa_register_nodes();
	if (ret < 0)
		goto out_reset_distance;

	setup_node_to_cpumask_map();

	return 0;
out_reset_distance:
	numa_reset_distance();
	return ret;
}

/**
 * dummy_numa_init() - Fallback dummy NUMA init
 *
 * Used if there's no underlying NUMA architecture, NUMA initialization
 * fails, or NUMA is disabled on the command line.
 *
 * Must online at least one node (node 0) and add memory blocks that cover all
 * allowed memory. It is unlikely that this function fails.
 *
 * Return: 0 on success, -errno on failure.
 */
static int __init dummy_numa_init(void)
{
	phys_addr_t start, end, mid;
	unsigned int cpu, ncpu;
	int nid, ret;

	if (gflux_numa_topology) {
		unsigned long size;

		start = memblock_start_of_DRAM();
		end = memblock_end_of_DRAM();
		size = end - start;
		for (nid = 0; nid < gflux_max_nodes; nid++) {
			unsigned long chunk;

			chunk = gflux_numa_node_chunk(size, PAGE_SIZE, nid,
						      gflux_max_nodes);
			ret = numa_add_memblk(nid, start, start + chunk);
			if (ret)
				return ret;
			node_set(nid, numa_nodes_parsed);
			start += chunk;
		}
		return 0;
	}

	start = memblock_start_of_DRAM();
	end = memblock_end_of_DRAM();
	if (!gflux_numa_emulation || gflux_max_nodes != 1) {
		ret = numa_add_memblk(0, start, end);
		if (ret)
			return ret;
		node_set(0, numa_nodes_parsed);
		for_each_possible_cpu(cpu)
			early_map_cpu_to_node(cpu, 0);
		return 0;
	}

	mid = ALIGN(start + ((end - start) >> 1), 1UL << SECTION_SIZE_BITS);
	if (mid <= start || mid >= end) {
		ret = numa_add_memblk(0, start, end);
		if (ret)
			return ret;
		node_set(0, numa_nodes_parsed);
		for_each_possible_cpu(cpu)
			early_map_cpu_to_node(cpu, 0);
		return 0;
	}

	ret = numa_add_memblk(0, start, mid);
	if (ret)
		return ret;
	ret = numa_add_memblk(1, mid, end);
	if (ret)
		return ret;

	ncpu = num_possible_cpus();
	for_each_possible_cpu(cpu)
		early_map_cpu_to_node(cpu, cpu < DIV_ROUND_UP(ncpu, 2) ? 0 : 1);

	node_set(0, numa_nodes_parsed);
	node_set(1, numa_nodes_parsed);
	pr_info("using two-node virtual topology\n");
	return 0;
}

/**
 * arch_numa_init() - Initialize NUMA
 *
 * Try each configured NUMA initialization method until one succeeds. The
 * last fallback is dummy single node config encompassing whole memory.
 */
void __init arch_numa_init(void)
{
	numa_init(dummy_numa_init);
}
