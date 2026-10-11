// SPDX-License-Identifier: GPL-2.0
#include <linux/mm.h>
#include <linux/memblock.h>
#include <linux/memory.h>
#include <linux/printk.h>
#include <linux/sizes.h>
#include <linux/swap.h>

#include <asm/numa.h>
#include <asm/platform.h>
#include <asm/ptpool.h>
#include <asm/boot_profile.h>

unsigned long memory_start, memory_end;

void *empty_zero_page;
EXPORT_SYMBOL(empty_zero_page);

unsigned long mem_size;
static unsigned long dma_mem_size;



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

/* R0 has already allocated and mapped this RAM; Linux only registers its own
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
			panic("cannot register R0 RAM with memblock");
		*base += chunk;
	}
}

void __init bootmem_init(unsigned long mem_sz, unsigned long dma_sz)
{
	unsigned long base_addr, normal_mem_size;

	dma_mem_size = ALIGN(dma_sz, MIN_MEMORY_BLOCK_SIZE);
	normal_mem_size = ALIGN(mem_sz, PAGE_SIZE);
	if (dma_mem_size < dma_sz || normal_mem_size < mem_sz ||
	    dma_mem_size > gflux_memory_size ||
	    normal_mem_size > gflux_memory_size - dma_mem_size)
		panic("boot memory exceeds R0 RAM allocation");
	mem_size = dma_mem_size + normal_mem_size;
	memory_start = gflux_memory_start;
	if (!mem_size || memory_start > ULONG_MAX - mem_size)
		panic("invalid R0 RAM allocation");
	memory_end = memory_start + mem_size;

	base_addr = memory_start;
	bootmem_add_region(&base_addr, dma_mem_size, MIN_MEMORY_BLOCK_SIZE);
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
	set_max_mapnr(max_low_pfn - ARCH_PFN_OFFSET);
}

static void __init zone_sizes_init(void)
{
	unsigned long zones_max_pfn[MAX_NR_ZONES] = { 0 };

#ifdef CONFIG_ZONE_DMA
	zones_max_pfn[ZONE_DMA] = PFN_DOWN(memory_start + dma_mem_size);
#endif
	zones_max_pfn[ZONE_NORMAL] = max_low_pfn;

	free_area_init(zones_max_pfn);
}

void __init misc_mem_init(void)
{
	early_memtest(min_low_pfn << PAGE_SHIFT, max_low_pfn << PAGE_SHIFT);
	arch_numa_init();
	gflux_boot_mark("sparse.begin");
	sparse_init();
	gflux_boot_mark("sparse.end");
	zone_sizes_init();
	gflux_boot_mark("zones.end");
	gflux_pt_init();
	gflux_boot_mark("ptpool.end");
	memblock_dump_all();
}

void __init mem_init(void)
{
	memblock_free_all();
}

/*
 * In our case __init memory is not part of the page allocator so there is
 * nothing to free.
 */
void free_initmem(void)
{
}

/*
 * Memory hotplug specific functions
 */
#ifdef CONFIG_MEMORY_HOTPLUG
/*
  * After memory hotplug the variables max_pfn, max_low_pfn and high_memory need
  * updating.
  */
static void update_end_of_memory_vars(u64 start, u64 size)
{
	unsigned long end_pfn = PFN_UP(start + size);

	if (end_pfn > max_pfn) {
		max_pfn = end_pfn;
		max_low_pfn = end_pfn;
		high_memory = (void *)__va(max_pfn * PAGE_SIZE - 1) + 1;
		memory_end = max_pfn << PAGE_SHIFT;
	}
}

int arch_add_memory(int nid, u64 start, u64 size, struct mhp_params *params)
{
	unsigned long start_pfn = start >> PAGE_SHIFT;
	unsigned long nr_pages = size >> PAGE_SHIFT;
	int ret;

	if (!pgprot_val(params->pgprot))
		pr_err("add_memory: pgprot is not set\n");

	ret = __add_pages(nid, start_pfn, nr_pages, params);
	WARN_ON_ONCE(ret);

	/* update max_pfn, max_low_pfn and high_memory */
	update_end_of_memory_vars(start_pfn << PAGE_SHIFT,
				  nr_pages << PAGE_SHIFT);

	return ret;
}

void __ref arch_remove_memory(u64 start, u64 size, struct vmem_altmap *altmap)
{
	unsigned long start_pfn = start >> PAGE_SHIFT;
	unsigned long nr_pages = size >> PAGE_SHIFT;

	__remove_pages(start_pfn, nr_pages, altmap);
}

#endif /* CONFIG_MEMORY_HOTPLUG */
