// SPDX-License-Identifier: GPL-2.0
/* Included only in the tested translation unit: private-state coverage. */
void gflux_layout_selftest(struct mm_struct *mm)
{
	unsigned long addr, saved_brk = mm->brk;
	unsigned int i;

	mmap_write_lock(mm);
	for (i = 0; i < layout_reserved_count; i++) {
		const struct gflux_reserved_range *range = &layout_reserved[i];
		struct vm_unmapped_area_info info = { .length = PAGE_SIZE };

		/* check_brk_limits uses this same MAP_FIXED get_unmapped_area path. */
		BUG_ON(!IS_ERR_VALUE(get_unmapped_area(NULL, range->start,
				PAGE_SIZE, 0, MAP_FIXED)));
		BUG_ON(!IS_ERR_VALUE(get_unmapped_area(NULL, range->end - PAGE_SIZE,
				PAGE_SIZE, 0, MAP_FIXED_NOREPLACE)));
		if (range->start >= PAGE_SIZE)
			BUG_ON(!IS_ERR_VALUE(get_unmapped_area(NULL, range->start - PAGE_SIZE,
					2 * PAGE_SIZE, 0, MAP_FIXED)));
		addr = layout_get_unmapped_area(range->start, PAGE_SIZE, 0, true);
		BUG_ON(IS_ERR_VALUE(addr) || !gflux_range_valid(addr, PAGE_SIZE));
		addr = layout_get_unmapped_area(range->start, PAGE_SIZE, 0, false);
		BUG_ON(IS_ERR_VALUE(addr) || !gflux_range_valid(addr, PAGE_SIZE));
		if (i < 2)
			continue;
		info.low_limit = range->start;
		info.high_limit = range->end + PAGE_SIZE;
		BUG_ON(layout_unmapped_area(&info) != range->end);
		info.flags = VM_UNMAPPED_AREA_TOPDOWN;
		info.low_limit = range->start - PAGE_SIZE;
		info.high_limit = range->end;
		BUG_ON(layout_unmapped_area(&info) != range->start - PAGE_SIZE);
	}
	/* The kernel-only low MMIO alias is absent from application roots. */
	addr = (1UL << 32) - PMD_SIZE;
	BUG_ON(get_unmapped_area(NULL, addr, PMD_SIZE, 0, MAP_FIXED) != addr);
	addr = 1UL << 32;
	BUG_ON(get_unmapped_area(NULL, addr, PAGE_SIZE, 0, MAP_FIXED) != addr);
	mm->brk = SZ_4M;
	mmap_write_unlock(mm);
	/* Match ELF exec: arch_randomize_brk owns the VMA read lock. */
	for (i = 0; i < 256; i++) {
		addr = arch_randomize_brk(mm);
		BUG_ON(!gflux_range_valid(addr, layout_heap_headroom));
	}
	mmap_write_lock(mm);
	mm->brk = saved_brk;
	mmap_write_unlock(mm);
	for (i = 2; i < layout_reserved_count; i++) {
		struct vm_area_struct *vma;
		unsigned long end = layout_reserved[i].end;

		addr = vm_mmap(NULL, end, PAGE_SIZE, PROT_READ | PROT_WRITE,
			       MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE | MAP_GROWSDOWN, 0);
		BUG_ON(addr != end);
		mmap_write_lock(mm);
		vma = find_vma(mm, end);
		BUG_ON(!vma || expand_downwards(vma, end - PAGE_SIZE) != -ENOMEM);
		BUG_ON(vma->vm_start != end);
		mmap_write_unlock(mm);
		BUG_ON(vm_munmap(end, PAGE_SIZE));
	}
	pr_info("gflux VMA admission test passed: fixed=1 boundaries=1 hints=1 brk_aslr=256 stack_guard=1\n");
}
