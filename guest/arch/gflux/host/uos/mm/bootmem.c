// SPDX-License-Identifier: GPL-2.0
#include <linux/mm.h>
#include <linux/memblock.h>
#include <linux/printk.h>
#include <linux/sizes.h>
#include <linux/swap.h>

#include <asm/numa.h>
#include <asm/platform.h>
#include <asm/ptpool.h>

unsigned long memory_start, memory_end;

void *empty_zero_page;
EXPORT_SYMBOL(empty_zero_page);

static unsigned long mem_size;

static inline void update_max_low_pfn(phys_addr_t end)
{
	unsigned long end_pfn = end >> PAGE_SHIFT;

	if (end_pfn > max_low_pfn)
		max_low_pfn = end_pfn;
}

static unsigned long __init bootmem_node_chunk(unsigned long size,
					       unsigned long unit, int nid,
					       int nr_nodes)
{
	u64 total_units = size / unit;
	u64 base_units = total_units / nr_nodes;
	u64 extra_units = total_units % nr_nodes;
	u64 chunk_units = base_units + (nid < extra_units);

	return (unsigned long)chunk_units * unit;
}

/* The host has already allocated and mapped this RAM; Linux only registers its own
 * allocator's ranges. There is no host page-allocation callback or mmap.
 */
static void __init bootmem_add_region(unsigned long *base, unsigned long size,
				      unsigned long unit)
{
	int nid, nr_nodes = 1;

#ifdef CONFIG_NUMA
	nr_nodes = gflux_max_nodes;
#endif
	for (nid = 0; nid < nr_nodes; nid++) {
		unsigned long chunk = bootmem_node_chunk(size, unit, nid, nr_nodes);

		if (!chunk)
			continue;
		if (memblock_add_node(*base, chunk, nid, 0))
			panic("cannot register host RAM with memblock");
		*base += chunk;
	}
}

void __init bootmem_init(unsigned long mem_sz)
{
	unsigned long base_addr, normal_mem_size;

	normal_mem_size = ALIGN(mem_sz, PAGE_SIZE);
	if (normal_mem_size < mem_sz || normal_mem_size > gflux_memory_size)
		panic("boot memory exceeds host RAM allocation");
	mem_size = normal_mem_size;
	memory_start = gflux_memory_start;
	if (!mem_size || memory_start > ULONG_MAX - mem_size)
		panic("invalid host RAM allocation");
	memory_end = memory_start + mem_size;

	base_addr = memory_start;
	bootmem_add_region(&base_addr, normal_mem_size, PAGE_SIZE);
	BUG_ON(base_addr != memory_end);
	gflux_pt_reserve();

	update_max_low_pfn(memory_end);
	min_low_pfn = PFN_DOWN(memory_start);
	pr_debug("gflux: kernel memory: 0x%lx - 0x%lx\n", memory_start, memory_end);
	empty_zero_page = memblock_alloc(PAGE_SIZE, PAGE_SIZE);
	memset(empty_zero_page, 0, PAGE_SIZE);
	max_pfn = max_low_pfn;
	high_memory = __va(max_low_pfn << PAGE_SHIFT);
}

void __init arch_zone_limits_init(unsigned long *zones_max_pfn)
{
	zones_max_pfn[ZONE_NORMAL] = max_low_pfn;
}

void __init misc_mem_init(void)
{
	early_memtest(min_low_pfn << PAGE_SHIFT, max_low_pfn << PAGE_SHIFT);
	arch_numa_init();
	gflux_pt_init();
	memblock_dump_all();
}


/*
 * In our case __init memory is not part of the page allocator so there is
 * nothing to free.
 */
void free_initmem(void)
{
}
