#include <linux/mm.h>
#include <linux/fs.h>
#include <linux/sched/mm.h>
#include <linux/mman.h>
#include <linux/rmap.h>
#include <asm/aspace.h>
#include <asm/runtime.h>
#include <linux/random.h>
#include <linux/security.h>
#include <linux/sizes.h>
#include <uapi/asm/gflux_boot.h>
#include <uapi/asm/mpk.h>

static struct gflux_reserved_range layout_reserved[GFLUX_BOOT_RESERVED_MAX + 2]
	__ro_after_init;
static unsigned int layout_reserved_count __ro_after_init;
static unsigned long layout_heap_headroom __ro_after_init;

int __init gflux_layout_init(const struct gflux_boot_info *boot)
{
	unsigned long previous = GFLUX_MPK_RETURN_ADDR + GFLUX_MPK_RETURN_AREA_SIZE;
	unsigned int i;

	if (!boot->reserved_count || boot->reserved_count > GFLUX_BOOT_RESERVED_MAX ||
	    !boot->memory_size || !PAGE_ALIGNED(boot->memory_size) ||
	    boot->memory_size > TASK_SIZE)
		return -EINVAL;
	layout_reserved[0] = (struct gflux_reserved_range) { 0, PAGE_SIZE };
	layout_reserved[1] = (struct gflux_reserved_range) { GFLUX_RODATA_ADDR, previous };
	for (i = 0; i < boot->reserved_count; i++) {
		const struct gflux_reserved_range *range = &boot->reserved[i];

		if (range->start < previous || range->end <= range->start ||
		    range->end > TASK_SIZE || !PAGE_ALIGNED(range->start) ||
		    !PAGE_ALIGNED(range->end))
			return -EINVAL;
		layout_reserved[i + 2] = *range;
		previous = range->end;
	}
	layout_reserved_count = boot->reserved_count + 2;
	/* Virtual placement slack only: no pages or VMAs are allocated here. */
	layout_heap_headroom = boot->memory_size;
	return 0;
}

static const struct gflux_reserved_range *layout_range_overlap(unsigned long addr,
						 unsigned long len, bool topdown)
{
	const struct gflux_reserved_range *overlap = NULL;
	unsigned int i;

	for (i = 0; i < layout_reserved_count; i++)
		if (addr < layout_reserved[i].end && addr + len > layout_reserved[i].start) {
			overlap = &layout_reserved[i];
			if (!topdown)
				break;
		}
	return overlap;
}

bool gflux_range_valid(unsigned long addr, unsigned long len)
{
	return len && len <= TASK_SIZE && addr <= TASK_SIZE - len &&
		PAGE_ALIGNED(addr) && PAGE_ALIGNED(len) && !layout_range_overlap(addr, len, false);
}

/* Unlike VMA admission, uaccess checks the exact (possibly unaligned) bytes. */
bool gflux_data_range_valid(unsigned long addr, unsigned long len)
{
	return !len || (len <= TASK_SIZE && addr <= TASK_SIZE - len &&
			!layout_range_overlap(addr, len, false));
}

int gflux_arch_mmap_check(unsigned long addr, unsigned long len, unsigned long flags)
{
	if ((flags & (MAP_FIXED | MAP_FIXED_NOREPLACE)) &&
	    !gflux_range_valid(addr, len))
		return -ENOMEM;
	return 0;
}

/* Linux still searches its VMA tree; skip immutable hardware-root holes. */
static unsigned long layout_unmapped_area(struct vm_unmapped_area_info *info)
{
	const struct gflux_reserved_range *overlap;
	unsigned long addr;

	for (;;) {
		if (info->high_limit <= info->low_limit ||
		    info->length > info->high_limit - info->low_limit)
			return -ENOMEM;
		addr = vm_unmapped_area(info);
		if (IS_ERR_VALUE(addr))
			return addr;
		overlap = layout_range_overlap(addr, info->length,
					      info->flags & VM_UNMAPPED_AREA_TOPDOWN);
		if (!overlap)
			return addr;
		if (info->flags & VM_UNMAPPED_AREA_TOPDOWN)
			info->high_limit = overlap->start;
		else
			info->low_limit = overlap->end;
	}
}

static unsigned long layout_get_unmapped_area(unsigned long addr, unsigned long len,
					     unsigned long flags, bool topdown)
{
	struct mm_struct *mm = current->mm;
	struct vm_area_struct *vma, *prev;
	struct vm_unmapped_area_info info = { .length = len };
	unsigned long end = arch_get_mmap_end(addr, len, flags);

	if (!len || len > end - mmap_min_addr)
		return -ENOMEM;
	if (flags & MAP_FIXED)
		return gflux_arch_mmap_check(addr, len, flags) ?: addr;
	if (addr && addr <= end - len) {
		addr = PAGE_ALIGN(addr);
		vma = find_vma_prev(mm, addr, &prev);
		if (addr >= mmap_min_addr && addr <= end - len &&
		    gflux_range_valid(addr, len) &&
		    (!vma || addr + len <= vm_start_gap(vma)) &&
		    (!prev || addr >= vm_end_gap(prev)))
			return addr;
	}
	info.flags = topdown ? VM_UNMAPPED_AREA_TOPDOWN : 0;
	info.low_limit = topdown ? PAGE_SIZE : mm->mmap_base;
	info.high_limit = topdown ? arch_get_mmap_base(addr, mm->mmap_base) : end;
	addr = layout_unmapped_area(&info);
	if (IS_ERR_VALUE(addr) && topdown) {
		info.flags = 0;
		info.low_limit = TASK_UNMAPPED_BASE;
		info.high_limit = end;
		addr = layout_unmapped_area(&info);
	}
	return addr;
}

unsigned long arch_get_unmapped_area_topdown(struct file *file, unsigned long addr,
		unsigned long len, unsigned long pgoff, unsigned long flags)
{
	return layout_get_unmapped_area(addr, len, flags, true);
}

unsigned long arch_randomize_brk(struct mm_struct *mm)
{
	struct vm_unmapped_area_info info = {
		.length = layout_heap_headroom,
		.low_limit = PAGE_ALIGN(mm->brk),
		.high_limit = TASK_SIZE,
	};
	unsigned long addr;
	unsigned int attempt;

	/* Keep the generic 64-bit 1 GiB ASLR window, excluding private ranges. */
	for (attempt = 0; attempt < 16; attempt++) {
		addr = randomize_page(mm->brk, SZ_1G);
		if (gflux_range_valid(addr, layout_heap_headroom) &&
		    !find_vma_intersection(mm, addr, addr + layout_heap_headroom))
			return addr;
	}
	addr = layout_unmapped_area(&info);
	/* If no full-lease gap exists, brk growth still has mandatory admission. */
	return IS_ERR_VALUE(addr) ? mm->brk : addr;
}

#ifdef CONFIG_GFLUX_SELFTEST
#include "../tests/mmap.c"
#endif

/* Raw physical access must never expose PAGE_TABLE reserve pages. */
int valid_phys_addr_range(phys_addr_t addr, size_t size)
{
	if (addr < memory_start || addr > memory_end)
		return 0;

	return size <= memory_end - addr && !gflux_pt_overlaps(addr, size);
}

int valid_mmap_phys_addr_range(unsigned long pfn, size_t size)
{
	if (pfn > memory_end >> PAGE_SHIFT)
		return 0;

	return valid_phys_addr_range((phys_addr_t)pfn << PAGE_SHIFT, size);
}

unsigned long arch_get_unmapped_area(struct file *filp, unsigned long addr,
				     unsigned long len, unsigned long pgoff,
				     unsigned long flags)
{
	return layout_get_unmapped_area(addr, len, flags, false);
}

/* Linux has selected/unmapped the interval; prepare only its host projection. */
int arch_prepare_mmap(unsigned long addr, unsigned long len, vm_flags_t flags)
{
	return gflux_aspace_reserve(current->mm, addr, len);
}

void arch_complete_mmap(struct vm_area_struct *vma)
{
	/* First-touch signal handling uses the existing per-VMA fault path. */
	if (vma_is_anonymous(vma))
		(void)anon_vma_prepare(vma);
}
