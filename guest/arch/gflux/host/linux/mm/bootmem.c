// SPDX-License-Identifier: GPL-2.0
#include <linux/mm.h>
#include <linux/memblock.h>
#include <linux/mman.h>
#include <linux/page_reporting.h>
#include <linux/workqueue.h>
#include <asm/host_call.h>
#include <asm/host_dev.h>
#include <asm/host_ops.h>
#include <asm/numa.h>

unsigned long memory_start;
unsigned long memory_end;
/* Inline sparsemem lookups in loadable modules use this bound too. */
EXPORT_SYMBOL(memory_end);

void *empty_zero_page;
EXPORT_SYMBOL(empty_zero_page);

static unsigned long mem_size;

#ifdef CONFIG_HAVE_ARCH_PFN_VALID
unsigned long gflux_memmap_end_pfn __ro_after_init;
EXPORT_SYMBOL(gflux_memmap_end_pfn);
#endif
/* Base-page MAP_SHARED anonymous regions support subrange hole punching.
 * Exclude an entire guest if any RAM mapping requested another backing.
 */
static bool reportable_ram __initdata = true;

static inline void update_max_low_pfn(phys_addr_t end)
{
	unsigned long end_pfn = end >> PAGE_SHIFT;

	if (end_pfn > max_low_pfn)
		max_low_pfn = end_pfn;
}

static void __init bootmem_alloc_region(unsigned long *base, unsigned long size,
					unsigned long alloc_align,
					unsigned long split_align,
					unsigned int alloc_flags)
{
	int nid;
	int nr_nodes;

	if (alloc_align != PAGE_SIZE || alloc_flags)
		reportable_ram = false;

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
			gflux_numa_node_chunk(size, split_align, nid, nr_nodes);
		if (!chunk_size)
			continue;

		chunk_start = (phys_addr_t)gflux_ops_page_alloc(
			(void *)chunk_base, chunk_size, alloc_align,
			GFLUX_PAGE_ALLOC_MAKE_FLAGS(nid, alloc_flags));
		if (!chunk_start || chunk_start != chunk_base) {
			gflux_debug("failed to allocate memory\n");
			host_exit_group(1);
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
#ifdef CONFIG_HAVE_ARCH_PFN_VALID
	gflux_memmap_end_pfn = pageblock_align(PFN_DOWN(memory_end));
#endif

	base_addr = memory_start;
	bootmem_alloc_region(&base_addr, mem_size, PAGE_SIZE, PAGE_SIZE, 0);
	if (base_addr != memory_end) {
		gflux_debug("bootmem layout mismatch: 0x%lx != 0x%lx\n",
			   base_addr, memory_end);
		host_exit_group(1);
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

/* Cold pages belong to the buddy again before unregister waits for the
 * reporting worker. Calling unregister from its own callback would deadlock.
 */
static struct page_reporting_dev_info ram_reporter;

static void disable_ram_reporting(struct work_struct *work)
{
	page_reporting_unregister(&ram_reporter);
}

static DECLARE_WORK(disable_report_work, disable_ram_reporting);

static int report_free_ram(struct page_reporting_dev_info *prdev,
			   struct scatterlist *sgl, unsigned int nents)
{
	struct scatterlist *sg;
	unsigned int i;

	for_each_sg(sgl, sg, nents, i) {
		unsigned long addr = page_to_phys(sg_page(sg));
		unsigned long length = sg->length;
		long ret;

		/* The destructive host operation only accepts whole pages from
		 * the registered physical window, isolated for this callback.
		 */
		if (sg->offset || !PAGE_ALIGNED(length) || addr < memory_start ||
		    addr >= memory_end || length > memory_end - addr)
			return -EINVAL;
		do {
			ret = host_madvise(addr, length, MADV_REMOVE);
		} while (ret == -EINTR);
		if (ret) {
			if (ret == -EOPNOTSUPP || ret == -EINVAL || ret == -EPERM ||
			    ret == -EACCES || ret == -ENOSYS) {
				pr_warn_once("gflux: disabling RAM reporting: %ld\n", ret);
				schedule_work(&disable_report_work);
			}
			/* The core puts back every isolated block unreported. */
			return ret;
		}
	}
	return 0;
}

static int __init gflux_report_ram_init(void)
{
	int err;

	if (!reportable_ram || page_poisoning_enabled_static())
		return 0;
	ram_reporter.report = report_free_ram;
	ram_reporter.order = PAGE_REPORTING_ORDER_UNSPECIFIED;
	/* A host MADV_REMOVE takes one contiguous range. Isolate only one
	 * block at a time, including on small guests with little free RAM.
	 */
	ram_reporter.capacity = 1;
	err = page_reporting_register(&ram_reporter);
	if (err)
		pr_warn("gflux: RAM reporting unavailable: %d\n", err);
	return 0;
}
late_initcall(gflux_report_ram_init);
