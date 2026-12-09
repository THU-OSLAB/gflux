// SPDX-License-Identifier: GPL-2.0
#include <linux/mm.h>
#include <linux/memblock.h>
#include <asm/host_dev.h>
#include <asm/host_ops.h>
#include <asm/numa.h>

unsigned long memory_start;
unsigned long memory_end;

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

static void __init bootmem_alloc_region(unsigned long *base, unsigned long size,
					unsigned long alloc_align,
					unsigned long split_align,
					unsigned int alloc_flags)
{
	int nid;
	int nr_nodes;

#ifdef CONFIG_NUMA
	nr_nodes = gflux_max_nodes;
#else
	nr_nodes = 1;
#endif
	for (nid = 0; nid < nr_nodes; nid++) {
		unsigned long chunk_size;
		phys_addr_t chunk_start;
		unsigned long chunk_base = *base;

		chunk_size =
			bootmem_node_chunk(size, split_align, nid, nr_nodes);
		if (!chunk_size)
			continue;

		chunk_start = (phys_addr_t)gflux_ops_page_alloc(
			(void *)chunk_base, chunk_size, alloc_align,
			GFLUX_PAGE_ALLOC_MAKE_FLAGS(nid, alloc_flags));
		if (!chunk_start || chunk_start != chunk_base) {
			gflux_debug("failed to allocate memory\n");
			gflux_ops_panic();
		}

		memblock_add_node(chunk_start, chunk_size, nid, 0);
		*base += chunk_size;
	}
}

void __init bootmem_init(unsigned long mem_sz)
{
	unsigned long base_addr;

	mem_size = ALIGN(mem_sz, PAGE_SIZE);
	memory_start = GFLUX_MEMORY_ADDR;
	memory_end = memory_start + mem_size;

	base_addr = memory_start;
	bootmem_alloc_region(&base_addr, mem_size, PAGE_SIZE, PAGE_SIZE, 0);
	if (base_addr != memory_end) {
		gflux_debug("bootmem layout mismatch: 0x%lx != 0x%lx\n",
			   base_addr, memory_end);
		gflux_ops_panic();
	}

	if (gflux_host_dev_call_mm(GFLUX_DEV_IO_REGISTER_RAM, mem_size))
		panic("cannot register guest RAM");

	update_max_low_pfn(memory_end);
	min_low_pfn = PFN_DOWN(memory_start);

	gflux_debug("kernel memory: 0x%lx - 0x%lx\n", memory_start, memory_end);

	empty_zero_page = memblock_alloc(PAGE_SIZE, PAGE_SIZE);
	memset(empty_zero_page, 0, PAGE_SIZE);

	max_pfn = max_low_pfn;
	high_memory = (void *)(max_low_pfn << PAGE_SHIFT);
}

void __init arch_zone_limits_init(unsigned long *zones_max_pfn)
{
	zones_max_pfn[ZONE_NORMAL] = max_low_pfn;
}

void __init misc_mem_init(void)
{
	early_memtest(min_low_pfn << PAGE_SHIFT, max_low_pfn << PAGE_SHIFT);
	arch_numa_init();
	memblock_dump_all();
}

/*
 * In our case __init memory is not part of the page allocator so there is
 * nothing to free.
 */
void free_initmem(void)
{
}
