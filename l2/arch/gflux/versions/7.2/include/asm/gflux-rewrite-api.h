/* SPDX-License-Identifier: GPL-2.0 */
static inline void *gflux_kvrealloc(void *array, size_t old_size,
				  size_t new_size, gfp_t flags)
{
	return kvrealloc(array, new_size, flags);
}

static inline struct page *gflux_follow_code_page(struct vm_area_struct *vma,
						 unsigned long address)
{
	struct page *page;
	long count;

	/* NULL locked retains the caller's mmap lock; NOFAULT forbids population.
	 * FORCE also permits inspecting execute-only pages through kernel RAM.
	 */
	count = get_user_pages_remote(vma->vm_mm, address, 1,
				      FOLL_GET | FOLL_NOFAULT | FOLL_FORCE,
				      &page, NULL);
	if (count == 1)
		return page;
	return ERR_PTR(count < 0 ? count : -EFAULT);
}
