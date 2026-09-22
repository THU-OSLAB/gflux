// SPDX-License-Identifier: GPL-2.0
/* Actual hostfs endpoint checks, never a replacement for mount/I/O acceptance. */
#include <linux/init.h>
#include <linux/io.h>
#include <linux/mm.h>
#include <linux/pci.h>
#include <linux/virtio_pci.h>

static void check_mmio_pte(void __iomem *mapping, phys_addr_t physical)
{
	unsigned long address = (unsigned long)mapping;
	pgd_t *pgd = pgd_offset_k(address);
	p4d_t *p4d = p4d_offset(pgd, address);
	pud_t *pud = pud_offset(p4d, address);
	pmd_t *pmd = pmd_offset(pud, address);
	pte_t *pte = pte_offset_kernel(pmd, address);
	unsigned long value = pte_val(READ_ONCE(*pte));

	BUG_ON((value & GFLUX_PFN_MASK) != (physical & PAGE_MASK));
	BUG_ON((value & (_PAGE_NX | _PAGE_PCD | _PAGE_PWT | _PAGE_PRESENT)) !=
	       (_PAGE_NX | _PAGE_PCD | _PAGE_PWT | _PAGE_PRESENT));
	BUG_ON(value & (_PAGE_PKEY_MASK | _PAGE_EXEC));
}

static int __init gflux_hostfs_mmio_test(void)
{
	struct pci_dev *dev = NULL;

	while ((dev = pci_get_device(0x1af4, 0x105a, dev))) {
		bool tested = false;
		int cap, msix;
		u32 table;

		BUG_ON(pci_enable_device_mem(dev));
		for (cap = pci_find_capability(dev, PCI_CAP_ID_VNDR); cap;
		     cap = pci_find_next_capability(dev, cap, PCI_CAP_ID_VNDR)) {
			u8 type, bar;
			u32 offset, length, queues;
			phys_addr_t physical;
			void __iomem *mapping;
			char tag[37] = {};

			pci_read_config_byte(dev, cap + VIRTIO_PCI_CAP_CFG_TYPE, &type);
			if (type != VIRTIO_PCI_CAP_DEVICE_CFG)
				continue;
			pci_read_config_byte(dev, cap + VIRTIO_PCI_CAP_BAR, &bar);
			pci_read_config_dword(dev, cap + VIRTIO_PCI_CAP_OFFSET, &offset);
			pci_read_config_dword(dev, cap + VIRTIO_PCI_CAP_LENGTH, &length);
			BUG_ON(bar >= PCI_STD_NUM_BARS || length < 40);
			physical = pci_resource_start(dev, bar) + offset;
			mapping = ioremap(physical, 40);
			BUG_ON(!mapping);
			check_mmio_pte(mapping, physical);
			memcpy_fromio(tag, mapping, 36);
			queues = readl(mapping + 36);
			BUG_ON(!queues || !tag[0]);
			iounmap(mapping);
			mapping = ioremap(physical, 40);
			BUG_ON(!mapping || readl(mapping + 36) != queues);
			iounmap(mapping);
			pr_info("gflux hostfs device config: tag=%s request_queues=%u\n", tag, queues);
			tested = true;
		}
		msix = pci_find_capability(dev, PCI_CAP_ID_MSIX);
		BUG_ON(!tested || !msix);
		pci_read_config_dword(dev, msix + PCI_MSIX_TABLE, &table);
		BUG_ON(ioremap(pci_resource_start(dev, table & PCI_MSIX_TABLE_BIR) +
			      (table & PCI_MSIX_TABLE_OFFSET), 16));
		BUG_ON(ioremap(0xfee00000, PAGE_SIZE));
		BUG_ON(ioremap(memory_start, PAGE_SIZE));
		pci_disable_device(dev);
		pr_info("gflux hostfs MMIO passed: device_config=1 uc=1 nx=1 flux_key=1 remap=1 msix_denied=1 lapic_denied=1 ram_denied=1\n");
	}
	return 0;
}
subsys_initcall_sync(gflux_hostfs_mmio_test);
