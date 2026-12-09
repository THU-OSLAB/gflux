/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __ASM_GFLUX_NUMA_H
#define __ASM_GFLUX_NUMA_H

#include <linux/types.h>

#include <asm/topology.h>
#include <asm-generic/numa.h>

extern int gflux_max_nodes;

/*
 * Size of node @nid's share of @size bytes: split @size into @unit-sized
 * pieces and hand the remainder out one piece each to the lowest node ids.
 * bootmem lays out the guest RAM with this split and dummy_numa_init() must
 * replay exactly the same chunks to the generic memblk layer.
 */
static inline unsigned long gflux_numa_node_chunk(unsigned long size,
						  unsigned long unit, int nid,
						  int nr_nodes)
{
	u64 total_units = size / unit;
	u64 base_units = total_units / nr_nodes;
	u64 extra_units = total_units % nr_nodes;
	u64 chunk_units = base_units + (nid < extra_units);

	return (unsigned long)chunk_units * unit;
}

#endif	/* __ASM_GFLUX_NUMA_H */
