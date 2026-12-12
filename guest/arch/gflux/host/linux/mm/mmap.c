#include "mm/internal.h"
#include <linux/mm.h>
#include <linux/fs.h>
#include <linux/sched/mm.h>
#include <linux/mman.h>
#include <linux/rmap.h>

#include <asm/vdso.h>

/* gflux physical addresses are identity-mapped inside this host-backed window. */
int valid_phys_addr_range(phys_addr_t addr, size_t size)
{
	if (addr < memory_start || addr > memory_end)
		return 0;

	return size <= memory_end - addr;
}

int valid_mmap_phys_addr_range(unsigned long pfn, size_t size)
{
	if (pfn > memory_end >> PAGE_SHIFT)
		return 0;

	return valid_phys_addr_range((phys_addr_t)pfn << PAGE_SHIFT, size);
}

/* The shared guest root reserves the vmalloc window for supervisor mappings. */
static bool overlaps_vmalloc(unsigned long addr, unsigned long len)
{
	return IS_ENABLED(CONFIG_RING2) && addr < VMALLOC_END &&
	       (addr >= VMALLOC_START || len > VMALLOC_START - addr);
}

#ifdef CONFIG_RING2
int gflux_arch_mmap_check(unsigned long addr, unsigned long len, unsigned long flags)
{
	if ((flags & (MAP_FIXED | MAP_FIXED_NOREPLACE)) && overlaps_vmalloc(addr, len))
		return -ENOMEM;
	return 0;
}
#endif

unsigned long arch_get_unmapped_area(struct file *filp, unsigned long addr,
		unsigned long len, unsigned long pgoff, unsigned long flags,
		vm_flags_t gflux_vm_flags)
{
	struct mm_struct *mm = current->mm;
	struct vm_area_struct *vma;
	struct vm_unmapped_area_info info = { 0 };
	unsigned long begin = mm->mmap_base;
	unsigned long end = STACK_TOP;

	if (flags & MAP_FIXED)
		return addr;

	if (len > end - begin)
		return -ENOMEM;

	if (addr) {
		addr = PAGE_ALIGN(addr);
		vma = find_vma(mm, addr);
		if (end - len >= addr && !overlaps_vmalloc(addr, len) &&
		    (!vma || addr + len <= vm_start_gap(vma)))
			return addr;
	}

	info.flags = 0;
	info.length = len;
	info.low_limit = IS_ENABLED(CONFIG_RING2) ? max(begin, VMALLOC_END) : begin;
	info.high_limit = end;
	info.align_mask = 0;
	info.align_offset = pgoff << PAGE_SHIFT;
	return vm_unmapped_area(&info);
}

/* Place the vDSO in the application address window the host backs. */
int gflux_vdso_unmapped_area(unsigned long len, unsigned long *base)
{
	*base = get_unmapped_area(NULL, 0, len, 0, 0);
	return IS_ERR_VALUE(*base) ? (long)*base : 0;
}
