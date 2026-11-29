/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_GFLUX_PAGE_H
#define _ASM_GFLUX_PAGE_H

#define ARCH_PFN_OFFSET (memory_start >> PAGE_SHIFT)

/*
 * guest's image and RAM use a biased direct map above TASK_SIZE, still in the
 * lower canonical half for CPL3. PTE PFNs and memblock ranges are physical;
 * kernel pointers must never be used as page-table frame addresses.
 */

#include <linux/const.h>

/* PAGE_SHIFT determines the page size */
#include <vdso/page.h>
#ifndef CONFIG_GFLUX_HOST_LINUX
#define GFLUX_DIRECT_BASE _AC(0x700000000000, UL)
#endif
#ifdef CONFIG_HUGETLB_PAGE
/* Huge pages use PMD-level 2MB leaves (PMD_SHIFT=21). */
#define HPAGE_SHIFT		21
#define HPAGE_SIZE		(_AC(1, UL) << HPAGE_SHIFT)
#define HPAGE_MASK		(~(HPAGE_SIZE - 1))
#define HUGETLB_PAGE_ORDER	(HPAGE_SHIFT - PAGE_SHIFT)
#endif

#ifdef CONFIG_GFLUX_HOST_LINUX
/* Match x86 Linux: data is NX unless the task requests READ_IMPLIES_EXEC. */
#define VMA_DATA_DEFAULT_FLAGS VMA_DATA_FLAGS_TSK_EXEC

#ifndef __ASSEMBLY__

#include <linux/pfn.h>
#include <linux/types.h>

struct page;

#ifndef clear_page
#define clear_page(page) memset((void *)(page), 0, PAGE_SIZE)
#endif
#define copy_page(to, from) memcpy((void *)(to), (void *)(from), PAGE_SIZE)
#define clear_user_page(page, vaddr, pg) clear_page(page)
#define copy_user_page(to, from, vaddr, pg) copy_page(to, from)

/* Four-level, 64-bit (P4D folded): one unsigned long per real level. */
typedef struct {
	unsigned long pte;
} pte_t;
typedef struct {
	unsigned long pmd;
} pmd_t;
typedef struct {
	unsigned long pud;
} pud_t;
typedef struct {
	unsigned long pgd;
} pgd_t;
typedef struct {
	unsigned long pgprot;
} pgprot_t;
typedef struct page *pgtable_t;

#define pte_val(x) ((x).pte)
#define pmd_val(x) ((x).pmd)
#define pud_val(x) ((x).pud)
#define pgd_val(x) ((x).pgd)
#define pgprot_val(x) ((x).pgprot)

#define __pte(x) ((pte_t){ (x) })
#define __pmd(x) ((pmd_t){ (x) })
#define __pud(x) ((pud_t){ (x) })
#define __pgd(x) ((pgd_t){ (x) })
#define __pgprot(x) ((pgprot_t){ (x) })

#define pte_get_bits(p, bits) ((p).pte & (bits))
#define pte_set_bits(p, bits) ((p).pte |= (bits))
#define pte_clear_bits(p, bits) ((p).pte &= ~(bits))
#define pte_is_zero(p) (!(p).pte)
#define pte_set_val(p, phys, prot) ((p).pte = (phys) | pgprot_val(prot))

typedef unsigned long phys_t;

extern unsigned long memory_start;
extern unsigned long memory_end;

#define PAGE_OFFSET (memory_start)

#define __va(x) ((void *)((unsigned long)(x)))
#define __pa(x) ((unsigned long)(x))

#define phys_to_pfn(p) ((unsigned long)((p) >> PAGE_SHIFT))
#define pfn_to_phys(pfn) ((phys_t)(pfn) << PAGE_SHIFT)

static inline unsigned long virt_to_pfn(const void *kaddr)
{
	return __pa(kaddr) >> PAGE_SHIFT;
}
#define virt_to_pfn virt_to_pfn

static inline void *pfn_to_virt(unsigned long pfn)
{
	return __va(pfn << PAGE_SHIFT);
}
#define pfn_to_virt pfn_to_virt

/*
 * phys_to_page / virt_to_page / page_to_phys are provided by
 * asm/pgtable-mmu.h (UML-canonical) to avoid duplicate definitions.
 */
#define virt_addr_valid(kaddr)                       \
	(((void *)(kaddr) >= (void *)PAGE_OFFSET) && \
	 ((void *)(kaddr) < (void *)memory_end))

void bootmem_init(unsigned long mem_size, unsigned long dma_size);
void misc_mem_init(void);

#include <asm-generic/memory_model.h>
#include <asm-generic/getorder.h>

#endif /* !__ASSEMBLY__ */
#else
#ifndef __ASSEMBLY__

#include <linux/compiler.h>
#include <linux/pfn.h>
#include <linux/types.h>

struct page;

#define clear_page(page)	memset((void *)(page), 0, PAGE_SIZE)
#define copy_page(to, from)	memcpy((void *)(to), (void *)(from), PAGE_SIZE)
#define clear_user_page(page, vaddr, pg)	clear_page(page)
#define copy_user_page(to, from, vaddr, pg)	copy_page(to, from)

/* Four-level, 64-bit (P4D folded): one unsigned long per real level. */
typedef struct { unsigned long pte; } pte_t;
typedef struct { unsigned long pmd; } pmd_t;
typedef struct { unsigned long pud; } pud_t;
typedef struct { unsigned long pgd; } pgd_t;
typedef struct { unsigned long pgprot; } pgprot_t;
typedef struct page *pgtable_t;

#define pte_val(x)	((x).pte)
#define pmd_val(x)	((x).pmd)
#define pud_val(x)	((x).pud)
#define pgd_val(x)	((x).pgd)
#define pgprot_val(x)	((x).pgprot)

#define __pte(x)	((pte_t) { (x) })
#define __pmd(x)	((pmd_t) { (x) })
#define __pud(x)	((pud_t) { (x) })
#define __pgd(x)	((pgd_t) { (x) })
#define __pgprot(x)	((pgprot_t) { (x) })

#define pte_get_bits(p, bits)	((p).pte & (bits))
#define pte_set_bits(p, bits)	((p).pte |= (bits))
#define pte_clear_bits(p, bits)	((p).pte &= ~(bits))
#define pte_is_zero(p)		(!(p).pte)
#define pte_set_val(p, phys, prot)	((p).pte = (phys) | pgprot_val(prot))

typedef unsigned long phys_t;

extern unsigned long memory_start, memory_end;

static inline bool gflux_pfn_in_ram(unsigned long pfn)
{
	return pfn >= (READ_ONCE(memory_start) >> PAGE_SHIFT) &&
		pfn < (READ_ONCE(memory_end) >> PAGE_SHIFT);
}
extern unsigned long gflux_physical_bias;

#define PAGE_OFFSET	(GFLUX_DIRECT_BASE + memory_start - gflux_physical_bias)

extern unsigned long gflux_seed_virt(unsigned long physical);
static __always_inline void *gflux_phys_virt(unsigned long physical)
{
	/* All VM-owned Seeds precede every private arena. RAM/PT pages keep
	 * the affine path, using the bias load already needed for translation.
	 */
	if (unlikely(physical < gflux_physical_bias))
		return (void *)gflux_seed_virt(physical);
	return (void *)(GFLUX_DIRECT_BASE + physical - gflux_physical_bias);
}
#define __va(x) gflux_phys_virt((unsigned long)(x))
extern unsigned long gflux_image_phys(unsigned long offset);
#define __pa(x) gflux_virt_phys((unsigned long)(x))
static __always_inline unsigned long gflux_virt_phys(unsigned long address)
{
	unsigned long offset = address - GFLUX_DIRECT_BASE;
	/* Data RAM and PT pages keep the affine fast path. Shared image pages
	 * live below the ordinary 128-MiB RAM window, outside struct page.
	 */
	if (unlikely(offset >= 59UL * 1024 * 1024 && offset < 128UL * 1024 * 1024))
		return gflux_image_phys(offset);
	return offset + gflux_physical_bias;
}

#define phys_to_pfn(p)	((unsigned long)((p) >> PAGE_SHIFT))
#define pfn_to_phys(pfn)	((phys_t)(pfn) << PAGE_SHIFT)

static inline unsigned long virt_to_pfn(const void *kaddr)
{
	return __pa(kaddr) >> PAGE_SHIFT;
}
#define virt_to_pfn virt_to_pfn

static inline void *pfn_to_virt(unsigned long pfn)
{
	return __va(pfn << PAGE_SHIFT);
}
#define pfn_to_virt pfn_to_virt

/*
 * phys_to_page / virt_to_page / page_to_phys are provided by
 * asm/pgtable-mmu.h (UML-canonical) to avoid duplicate definitions.
 */
#define virt_addr_valid(kaddr)	(((void *)(kaddr) >= (void *)PAGE_OFFSET) && \
				 ((void *)(kaddr) < __va(memory_end)))

void bootmem_init(unsigned long mem_size, unsigned long dma_size);
void misc_mem_init(void);

#include <asm-generic/memory_model.h>
#include <asm-generic/getorder.h>

#endif /* !__ASSEMBLY__ */
#endif

#endif /* _ASM_GFLUX_PAGE_H */
