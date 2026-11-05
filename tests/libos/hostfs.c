// SPDX-License-Identifier: GPL-2.0
/* Actual hostfs endpoint checks, never a replacement for mount/I/O acceptance. */
#include <linux/init.h>
#include <linux/io.h>
#include <linux/mm.h>
#include <linux/pci.h>
#include <linux/virtio_pci.h>
#include <linux/uaccess.h>
#include <asm/r0_call.h>
#include <uapi/gflux/boot.h>

static long msix_write_test(unsigned long address, u32 value)
{
	return gflux_abi_syscall3(GFLUX_R0_SYSCALL_MSIX_WRITE, address, 0, value);
}

static void check_msix(struct pci_dev *dev, phys_addr_t table)
{
	void __iomem *cookie = ioremap(table, PCI_MSIX_ENTRY_SIZE);
	u32 value, source = 0x12345678;
#ifdef CONFIG_PCI_MSI
	void *resources;
#endif

	BUG_ON(!cookie || !gflux_mmio_cookie(cookie));
	BUG_ON(gflux_mmio_pfn_allowed(table & PAGE_MASK));
	BUG_ON(copy_from_kernel_nofault(&value, &source, sizeof(value)) || value != source);
	BUG_ON(copy_from_kernel_nofault(&value, (void *)(unsigned long)cookie, sizeof(value)) != -EFAULT);
	BUG_ON(copy_to_kernel_nofault((void *)(unsigned long)cookie, &value, sizeof(value)) != -EFAULT);
	/* An unbound entry may be masked/read, never armed or redirected. */
	BUG_ON(msix_write_test(table + PCI_MSIX_ENTRY_VECTOR_CTRL, 1));
	BUG_ON(readl(cookie + PCI_MSIX_ENTRY_VECTOR_CTRL) != 1);
	BUG_ON(msix_write_test(table + PCI_MSIX_ENTRY_VECTOR_CTRL, 0) != -EPERM);
	BUG_ON(msix_write_test(table + PCI_MSIX_ENTRY_LOWER_ADDR, 0xfee00000) != -EPERM);
	BUG_ON(msix_write_test(table + 1, 0) != -EINVAL);
	iounmap(cookie);
#ifdef CONFIG_PCI_MSI
	/* Exercise real generic MSI-X setup/teardown, not a private table writer.
	 * No DMA queue yet: this checks programming/lifetime, not hardware IRQs.
	 */
	/* Invalid copyout must not consume a slot or bind this identity. The
	 * generic allocation immediately below must still succeed and rebind.
	 */
	BUG_ON(gflux_abi_syscall3(GFLUX_R0_SYSCALL_IRQ_BIND,
		dev->bus->number << 8 | dev->devfn, 0, 1) != -EINVAL);
	resources = devres_open_group(&dev->dev, NULL, GFP_KERNEL);
	BUG_ON(!resources);
	BUG_ON(pci_alloc_irq_vectors(dev, 1, 1, PCI_IRQ_MSIX) != 1);
	pci_free_irq_vectors(dev);
	BUG_ON(pci_alloc_irq_vectors(dev, 1, 1, PCI_IRQ_MSIX) != 1);
	pci_free_irq_vectors(dev);
	pr_info("gflux MSI-X lifecycle passed: generic_alloc=1 free=1 rebind=1 invalid_copyout=1\n");
	/* MSI core allocates persistent device data even for unmanaged vectors.
	 * Drop only this test's resources before the real driver's probe.
	 */
	devres_release_group(&dev->dev, resources);
	BUG_ON(dev->dev.msi.data || !list_empty(&dev->dev.devres_head));
#endif
}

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
		check_msix(dev, pci_resource_start(dev, table & PCI_MSIX_TABLE_BIR) +
			   (table & PCI_MSIX_TABLE_OFFSET));
		BUG_ON(ioremap(0xfee00000, PAGE_SIZE));
		BUG_ON(ioremap(memory_start, PAGE_SIZE));
		pci_disable_device(dev);
		pr_info("gflux hostfs MMIO/MSI-X passed: device_config=1 uc=1 nx=1 flux_key=1 remap=1 msix_cookie_unmapped=1 msix_policy=1 lapic_denied=1 ram_denied=1\n");
	}
	return 0;
}
subsys_initcall_sync(gflux_hostfs_mmio_test);
