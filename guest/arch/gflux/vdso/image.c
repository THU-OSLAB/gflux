// SPDX-License-Identifier: GPL-2.0
#include <linux/elf.h>
#include <linux/memblock.h>
#include <linux/mm.h>
#include <linux/slab.h>
#include <linux/vdso_datastore.h>
#include <vdso/datapage.h>

#include <asm/vdso.h>

#include <asm/host_vdso.h>

extern const char gflux_vdso_start[];
extern const char gflux_vdso_end[];

static void *vdso_code;
static unsigned long vdso_size;

bool gflux_vdso_exec_page(const struct page *page)
{
	unsigned long address = (unsigned long)page_address(page);

	return vdso_code && address >= (unsigned long)vdso_code &&
		address - (unsigned long)vdso_code < vdso_size;
}

bool gflux_vdso_shared_page(const struct page *page)
{
	if (gflux_vdso_exec_page(page))
		return true;
	if (page == virt_to_page(vdso_k_time_data))
		return true;
	if (IS_ENABLED(CONFIG_VDSO_GETRANDOM) &&
	    page == virt_to_page(vdso_k_rng_data))
		return true;
	return false;
}

static int vdso_mremap(const struct vm_special_mapping *sm,
		      struct vm_area_struct *vma)
{
	vma->vm_mm->context.vdso = vma->vm_start;
	return 0;
}

static struct vm_special_mapping vdso_mapping = {
	.name = "[vdso]",
	.mremap = vdso_mremap,
};

/*
 * Text must live in managed RAM for application page tables. The generic
 * 7.2 datastore allocates vvar pages separately and owns namespace faults.
 */
void __init gflux_vdso_init(void)
{
	BUILD_BUG_ON(VDSO_NR_PAGES != 4);
	vdso_size = gflux_vdso_end - gflux_vdso_start;
	if (!vdso_size || !PAGE_ALIGNED(vdso_size) ||
	    memcmp(gflux_vdso_start, ELFMAG, SELFMAG))
		panic("invalid built-in gflux vDSO");

	vdso_code = memblock_alloc(vdso_size, PAGE_SIZE);
	if (!vdso_code)
		panic("cannot allocate gflux vDSO pages");
	memcpy(vdso_code, gflux_vdso_start, vdso_size);
}

static int __init vdso_init_pages(void)
{
	unsigned int count = vdso_size >> PAGE_SHIFT;
	struct page **pages;
	unsigned int i;

	pages = kcalloc(count + 1, sizeof(*pages), GFP_KERNEL);
	if (!pages)
		panic("cannot allocate gflux vDSO page list");
	for (i = 0; i < count; i++)
		pages[i] = virt_to_page(vdso_code + i * PAGE_SIZE);
	vdso_mapping.pages = pages;
	return 0;
}
arch_initcall(vdso_init_pages);

int gflux_map_vdso(struct mm_struct *mm)
{
	unsigned long vvar_size = VDSO_NR_PAGES * PAGE_SIZE;
	struct vm_area_struct *vma;
	unsigned long base;
	int ret;

	if (mmap_write_lock_killable(mm))
		return -EINTR;
	mm->context.vdso = 0;
	ret = gflux_vdso_unmapped_area(vvar_size + vdso_size, &base);
	if (ret)
		goto out;
	vma = vdso_install_vvar_mapping(mm, base);
	ret = PTR_ERR_OR_ZERO(vma);
	if (ret)
		goto out;
	base += vvar_size;
	vma = _install_special_mapping(mm, base, vdso_size,
		VM_READ | VM_EXEC | VM_MAYREAD | VM_MAYWRITE | VM_MAYEXEC,
		&vdso_mapping);
	ret = PTR_ERR_OR_ZERO(vma);
	if (!ret)
		mm->context.vdso = base;
out:
	mmap_write_unlock(mm);
	return ret;
}
