/* SPDX-License-Identifier: GPL-2.0 */
#define gflux_base_page_mapcount(page) page_mapcount(page)
static inline void gflux_runtime_file_rmap(struct vm_area_struct *vma, struct page *page)
{
	inc_mm_counter(vma->vm_mm, mm_counter_file(page));
	page_add_file_rmap(page, vma, false);
}
