// SPDX-License-Identifier: GPL-2.0
/* Included by runtime.c only in correctness images. Inspect the real child
 * PTE: distinct context pointers alone would not detect an inherited mapping.
 */
static void runtime_assert_resident(struct mm_struct *mm, struct page *page)
{
	pgd_t *pgd = pgd_offset(mm, GFLUX_RUNTIME_HEADER_ADDR);
	p4d_t *p4d = p4d_offset(pgd, GFLUX_RUNTIME_HEADER_ADDR);
	pud_t *pud = pud_offset(p4d, GFLUX_RUNTIME_HEADER_ADDR);
	pmd_t *pmd = pmd_offset(pud, GFLUX_RUNTIME_HEADER_ADDR);
	pte_t pte = READ_ONCE(*pte_offset_kernel(pmd, GFLUX_RUNTIME_HEADER_ADDR));
	struct vm_area_struct *vma = vma_lookup(mm, GFLUX_RUNTIME_HEADER_ADDR);

	BUG_ON(!pte_present(pte) || pte_page(pte) != page || pte_write(pte));
	BUG_ON((pte_val(pte) & (_PAGE_PKEY_MASK | _PAGE_NX)) !=
	       (_PAGE_SHARED_KEY | _PAGE_NX));
	BUG_ON(!vma || vma->anon_vma || (vma->vm_flags & VM_MIXEDMAP));
	pr_info_once("gflux runtime transaction passed: resident=1 private_pfn=1 inherit_pte=0 mixedmap=0\n");
}
