/* SPDX-License-Identifier: GPL-2.0 */
static inline void *gflux_kvrealloc(void *array, size_t old_size,
				  size_t new_size, gfp_t flags)
{
	return kvrealloc(array, old_size, new_size, flags);
}

static inline struct page *gflux_follow_code_page(struct vm_area_struct *vma,
						 unsigned long address)
{
	return follow_page(vma, address, FOLL_GET);
}
