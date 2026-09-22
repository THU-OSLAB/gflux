// SPDX-License-Identifier: GPL-2.0
/* Firmware-assigned, R0-authorized endpoints; no raw port I/O in R3. */
#include <linux/init.h>
#include <linux/pci.h>
#include <uapi/asm/gflux_boot.h>

static long config_service(bool write, unsigned int bdf, int where, int size, u32 value)
{
	long result = write ? GFLUX_SERVICE_PCI_WRITE : GFLUX_SERVICE_PCI_READ;
	unsigned long access = ((unsigned long)where << 8) | size;

	asm volatile("int %4" : "+a"(result) : "D"((unsigned long)bdf),
		"S"(access), "d"((unsigned long)value), "i"(GFLUX_SERVICE_VECTOR)
		: "memory", "cc");
	return result;
}

static int gflux_pci_read(struct pci_bus *bus, unsigned int devfn, int where,
			  int size, u32 *value)
{
	long result = config_service(false, bus->number << 8 | devfn, where, size, 0);

	*value = result < 0 ? ~0U : result;
	return result < 0 ? PCIBIOS_DEVICE_NOT_FOUND : PCIBIOS_SUCCESSFUL;
}

static int gflux_pci_write(struct pci_bus *bus, unsigned int devfn, int where,
			   int size, u32 value)
{
	long result = config_service(true, bus->number << 8 | devfn, where, size, value);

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
	pci_add_resource(&bridge->windows, &gflux_pci_busn);
	/* R0 already froze the firmware allocation: no reassignment/hotplug. */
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
