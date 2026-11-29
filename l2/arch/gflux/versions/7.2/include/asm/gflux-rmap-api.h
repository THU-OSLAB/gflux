/* SPDX-License-Identifier: GPL-2.0 */
#define gflux_base_page_mapcount(page) folio_mapcount(page_folio(page))
static inline void gflux_runtime_file_rmap(struct vm_area_struct *vma, struct page *page)
{
	struct folio *folio = page_folio(page);

	inc_mm_counter(vma->vm_mm, mm_counter_file(folio));
	folio_add_file_rmap_pte(folio, page, vma);
}
