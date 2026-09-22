// SPDX-License-Identifier: GPL-2.0
/* Fixed-device MMIO grants. No raw physical direct map is exposed to R3. */
#include <linux/io.h>
#include <linux/ioremap.h>
#include <linux/mm.h>
#include <linux/overflow.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/vmalloc.h>
#include <uapi/asm/gflux_boot.h>

/* Fixed boot inventory: grants outlive aliases, until whole VM teardown.
 * Device detach/reassignment is not exposed by this transport.
 */
#define MAX_MMIO_GRANTS 64
static struct {
	phys_addr_t start, end;
} grants[MAX_MMIO_GRANTS];
static unsigned int grant_count;
static DEFINE_SPINLOCK(grant_lock);

static long msix_service(unsigned long operation, unsigned long first,
			 unsigned long second, unsigned long value)
{
	long result = operation;

	asm volatile("int %4" : "+a"(result) : "D"(first), "S"(second), "d"(value),
		"i"(GFLUX_SERVICE_VECTOR) : "memory", "cc");
	return result;
}

u32 gflux_msix_read(const volatile void __iomem *address)
{
	long result = msix_service(GFLUX_SERVICE_MSIX_READ, (unsigned long)address, 0, 0);

	WARN_ON_ONCE(result < 0);
	return result < 0 ? ~0U : result;
}
EXPORT_SYMBOL(gflux_msix_read);

void gflux_msix_write(u32 value, volatile void __iomem *address)
{
	WARN_ON_ONCE(msix_service(GFLUX_SERVICE_MSIX_WRITE, (unsigned long)address, 0, value));
}
EXPORT_SYMBOL(gflux_msix_write);

static int grant_mmio(phys_addr_t start, size_t size)
{
	long result = GFLUX_SERVICE_MMIO_CHECK;
	unsigned long flags;
	unsigned int i;

	asm volatile("int %3" : "+a"(result) : "D"(start), "S"(size),
		"i"(GFLUX_SERVICE_VECTOR) : "memory", "cc");
	if (result)
		return result;
	spin_lock_irqsave(&grant_lock, flags);
	for (i = 0; i < grant_count; i++)
		if (start >= grants[i].start && start + size <= grants[i].end)
			goto out;
	if (grant_count == MAX_MMIO_GRANTS) {
		result = -ENOSPC;
		goto out;
	}
	grants[grant_count].start = start;
	grants[grant_count].end = start + size;
	grant_count++;
out:
	spin_unlock_irqrestore(&grant_lock, flags);
	return result;
}

bool gflux_mmio_pfn_allowed(phys_addr_t physical)
{
	unsigned long flags;
	unsigned int i;
	bool found = false;

	spin_lock_irqsave(&grant_lock, flags);
	for (i = 0; i < grant_count; i++)
		if (physical >= grants[i].start && physical < grants[i].end) {
			found = true;
			break;
		}
	spin_unlock_irqrestore(&grant_lock, flags);
	return found;
}

void __iomem *ioremap(phys_addr_t physical, size_t size)
{
	struct vm_struct *area;
	unsigned long offset = physical & ~PAGE_MASK;
	unsigned long address;
	pgprot_t prot = __pgprot(pgprot_val(PAGE_KERNEL) | _PAGE_PCD | _PAGE_PWT);
	phys_addr_t end;

	if (!size || check_add_overflow(physical, size, &end) ||
	    check_add_overflow(size, offset + PAGE_SIZE - 1, &size))
		return NULL;
	/* Authorize the original byte range, not its page-rounded neighbours.
	 * No PTE and no DMA grant is created for this cookie.
	 */
	if (!msix_service(GFLUX_SERVICE_MSIX_CHECK, physical, end - physical, 0))
		return (void __iomem *)(unsigned long)physical;
	physical &= PAGE_MASK;
	size &= PAGE_MASK;
	if (grant_mmio(physical, size))
		return NULL;
	area = get_vm_area(size, VM_IOREMAP);
	if (!area)
		return NULL;
	area->phys_addr = physical;
	address = (unsigned long)area->addr;
	if (ioremap_page_range(address, address + size, physical, prot)) {
		free_vm_area(area);
		return NULL;
	}
	return (void __iomem *)(address + offset);
}
EXPORT_SYMBOL(ioremap);

void iounmap(volatile void __iomem *address)
{
	void *base = (void *)((unsigned long)address & PAGE_MASK);

	if (gflux_mmio_cookie(address))
		return;
	if (is_ioremap_addr(base))
		vunmap(base);
}
EXPORT_SYMBOL(iounmap);
