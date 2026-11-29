// SPDX-License-Identifier: GPL-2.0
/* Firmware-assigned, host-authorized endpoints; no raw port I/O in guest. */
#include <linux/init.h>
#include <linux/pci.h>
#include <asm/host_call.h>
#include <gflux/uos/boot.h>

static long config_syscall(bool write, unsigned int bdf, int where, int size, u32 value)
{
	unsigned long access = ((unsigned long)where << 8) | size;

	return gflux_abi_syscall3(write ? GFLUX_HOST_SYSCALL_PCI_WRITE : GFLUX_HOST_SYSCALL_PCI_READ,
				 (unsigned long)bdf, access, value);
}

static int gflux_pci_read(struct pci_bus *bus, unsigned int devfn, int where,
			  int size, u32 *value)
{
	long result = config_syscall(false, bus->number << 8 | devfn, where, size, 0);

	*value = result < 0 ? ~0U : result;
	return result < 0 ? PCIBIOS_DEVICE_NOT_FOUND : PCIBIOS_SUCCESSFUL;
}

static int gflux_pci_write(struct pci_bus *bus, unsigned int devfn, int where,
			   int size, u32 value)
{
	long result = config_syscall(true, bus->number << 8 | devfn, where, size, value);

	return result < 0 ? PCIBIOS_SET_FAILED : PCIBIOS_SUCCESSFUL;
}

static struct pci_ops gflux_pci_ops = {
	.read = gflux_pci_read,
	.write = gflux_pci_write,
};

static struct resource gflux_pci_mem = {
	.name = "gflux PCI MMIO",
	.start = 0xc0000000,
	.end = 0xfebfffff,
	.flags = IORESOURCE_MEM,
};

/* The host admits only fixed, firmware-assigned 64-bit BARs above its 64-GiB
 * direct-map ceiling. These resources never alias leased Linux RAM; ioremap
 * still requires an exact host grant for each device register page.
 */
static struct resource gflux_pci_high_mem = {
	.name = "gflux PCI high MMIO",
	.start = 64ULL << 30,
	.end = (1ULL << 46) - 1,
	.flags = IORESOURCE_MEM | IORESOURCE_MEM_64,
};

static struct resource gflux_pci_busn = {
	.name = "gflux PCI root bus",
	.start = 0,
	.end = 0,
	.flags = IORESOURCE_BUS,
};

static int __init gflux_pci_init(void)
{
	struct pci_host_bridge *bridge;
	int ret;

	bridge = pci_alloc_host_bridge(0);
	if (!bridge)
		return -ENOMEM;
	bridge->ops = &gflux_pci_ops;
	bridge->busnr = 0;
	pci_add_resource(&bridge->windows, &gflux_pci_mem);
	pci_add_resource(&bridge->windows, &gflux_pci_high_mem);
	pci_add_resource(&bridge->windows, &gflux_pci_busn);
	/* The host already froze the firmware allocation: no reassignment/hotplug. */
	ret = pci_scan_root_bus_bridge(bridge);
	if (ret) {
		pci_free_host_bridge(bridge);
		return ret;
	}
	pci_bus_claim_resources(bridge->bus);
	pci_bus_add_devices(bridge->bus);
	return 0;
}
subsys_initcall(gflux_pci_init);
