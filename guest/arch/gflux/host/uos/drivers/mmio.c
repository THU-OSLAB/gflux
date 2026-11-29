// SPDX-License-Identifier: GPL-2.0
/* Fixed-device MMIO grants. No raw physical direct map is exposed to guest. */
#include <linux/io.h>
#include <linux/ioremap.h>
#include <linux/mm.h>
#include <linux/overflow.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/vmalloc.h>
#include <asm/host_call.h>
#include <gflux/uos/syscall.h>
#include <gflux/uos/boot.h>

/* Fixed boot inventory: grants outlive aliases, until whole VM teardown.
 * Device detach/reassignment is not exposed by this transport.
 */
#define MAX_MMIO_GRANTS 64
static struct {
	phys_addr_t start, end;
} grants[MAX_MMIO_GRANTS];
static unsigned int grant_count;
static DEFINE_SPINLOCK(grant_lock);

u32 gflux_mmio_read(const volatile void __iomem *address, unsigned int width)
{
	long result = gflux_abi_syscall3(GFLUX_HOST_SYSCALL_MSIX_READ,
					(unsigned long)address, width, 0);
	WARN_ON_ONCE(result < 0);
	return result < 0 ? ~0U : result;
}
void gflux_mmio_write(u32 value, volatile void __iomem *address, unsigned int width)
{
	WARN_ON_ONCE(gflux_abi_syscall3(GFLUX_HOST_SYSCALL_MSIX_WRITE,
				       (unsigned long)address, width, value));
}

u32 gflux_msix_read(const volatile void __iomem *address)
{
	long result = gflux_abi_syscall3(GFLUX_HOST_SYSCALL_MSIX_READ,
					(unsigned long)address, 0, 0);

	WARN_ON_ONCE(result < 0);
	return result < 0 ? ~0U : result;
}
EXPORT_SYMBOL(gflux_msix_read);

void gflux_msix_write(u32 value, volatile void __iomem *address)
{
	WARN_ON_ONCE(gflux_abi_syscall3(GFLUX_HOST_SYSCALL_MSIX_WRITE,
				       (unsigned long)address, 0, value));
}
EXPORT_SYMBOL(gflux_msix_write);

static int cache_mmio_grant(phys_addr_t start, size_t size)
{
	long result = 0;
	unsigned long flags;
	unsigned int i;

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
	long kind;

	if (!size || check_add_overflow(physical, size, &end) ||
	    check_add_overflow(size, offset + PAGE_SIZE - 1, &size))
		return NULL;
	/* The host classifies exact MSI-X bytes or authorizes every rounded MMIO
	 * page. Device control views overlapping table pages also use cookies.
	 * A cookie creates neither a PTE nor a DMA grant.
	 */
	kind = gflux_abi_syscall2(GFLUX_HOST_SYSCALL_MMIO_CLASSIFY, physical, end - physical);
	if (kind == GFLUX_MMIO_MSIX)
		return (void __iomem *)(unsigned long)physical;
	if (kind != GFLUX_MMIO_DIRECT)
		return NULL;
	physical &= PAGE_MASK;
	size &= PAGE_MASK;
	if (cache_mmio_grant(physical, size))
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
