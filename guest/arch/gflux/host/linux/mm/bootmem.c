// SPDX-License-Identifier: GPL-2.0
#include <linux/mm.h>
#include <linux/memblock.h>
#include <linux/mman.h>
#include <linux/page_reporting.h>
#include <linux/workqueue.h>
#include <asm/host_call.h>
#include <asm/host_dev.h>
#include <asm/numa.h>
#include <asm/sections.h>

unsigned long memory_start;
unsigned long memory_end;
EXPORT_SYMBOL(memory_end);

void *empty_zero_page;
EXPORT_SYMBOL(empty_zero_page);

/* The RAM memfd reads as zero after a hole punch. Kernel threads often
 * allocate zeroed ranges (notably task stacks) that are only partly used.
 * Keep ordinary process allocations and atomic contexts on the local path.
 */
void gflux_clear_pages(void *ptr, unsigned int npages)
{
	unsigned long addr = (unsigned long)ptr;
	unsigned long bytes = (unsigned long)npages << PAGE_SHIFT;

	if ((current->flags & PF_KTHREAD) && !in_atomic() && !irqs_disabled() &&
	    addr >= memory_start && addr < memory_end && bytes <= memory_end - addr &&
	    !host_madvise(addr, bytes, MADV_REMOVE))
		return;
	memset(ptr, 0, bytes);
}

/* The host process mapped the whole RAM window before it started the guest. */
static void __init bootmem_add_ram(unsigned long bytes)
{
	int nr_nodes = IS_ENABLED(CONFIG_NUMA) ? gflux_max_nodes : 1;
	unsigned long base = memory_start;
	int nid;

	for (nid = 0; nid < nr_nodes; nid++) {
		unsigned long size = gflux_numa_node_chunk(bytes, PAGE_SIZE, nid, nr_nodes);

		if (!size)
			continue;
		memblock_add_node(base, size, nid, 0);
		base += size;
	}
}

void __init bootmem_init(unsigned long mem_size)
{
	mem_size = ALIGN(mem_size, PAGE_SIZE);
	memory_start = GFLUX_PHYS_BASE;
	memory_end = memory_start + mem_size;

	bootmem_add_ram(mem_size);
	if (gflux_host_dev_call_mm(GFLUX_DEV_IO_REGISTER_RAM, mem_size))
		panic("cannot register guest RAM");

	max_low_pfn = PFN_DOWN(memory_end);
	min_low_pfn = PFN_DOWN(memory_start);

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

void free_initmem(void)
{
	/* The page-aligned init sections are private ELF mappings outside
	 * guest RAM. Drop their backing while retaining the address range.
	 */
	host_madvise((unsigned long)__init_begin, __init_end - __init_begin, MADV_DONTNEED);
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

	if (page_poisoning_enabled_static())
		return 0;
	ram_reporter.report = report_free_ram;
	/* Include sub-pageblock extents and let each reporting cycle drain
	 * several ranges even when the guest has a short free list.
	 */
	ram_reporter.order = 4;
	ram_reporter.capacity = 8;
	err = page_reporting_register(&ram_reporter);
	if (err)
		pr_warn("gflux: RAM reporting unavailable: %d\n", err);
	return 0;
}
late_initcall(gflux_report_ram_init);
