/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_GFLUX_IO_H
#define _ASM_GFLUX_IO_H

#ifdef CONFIG_GFLUX_HOST_LINUX
#include <asm/bug.h>
#include <asm/host_io.h>
#else
#include <linux/types.h>
#endif

#ifdef CONFIG_GFLUX_HOST_LINUX
#define __raw_readb __raw_readb
static inline u8 __raw_readb(const volatile void __iomem *addr)
{
	int ret;
	u8 value;

	ret = gflux_host_iomem_access(addr, &value, sizeof(value), 0);
	WARN(ret, "error reading iomem %p", addr);

	return value;
}

#define __raw_readw __raw_readw
static inline u16 __raw_readw(const volatile void __iomem *addr)
{
	int ret;
	u16 value;

	ret = gflux_host_iomem_access(addr, &value, sizeof(value), 0);
	WARN(ret, "error reading iomem %p", addr);

	return value;
}

#define __raw_readl __raw_readl
static inline u32 __raw_readl(const volatile void __iomem *addr)
{
	int ret;
	u32 value;

	ret = gflux_host_iomem_access(addr, &value, sizeof(value), 0);
	WARN(ret, "error reading iomem %p", addr);

	return value;
}

#ifdef CONFIG_64BIT
#define __raw_readq __raw_readq
static inline u64 __raw_readq(const volatile void __iomem *addr)
{
	int ret;
	u64 value;

	ret = gflux_host_iomem_access(addr, &value, sizeof(value), 0);
	WARN(ret, "error reading iomem %p", addr);

	return value;
}
#endif /* CONFIG_64BIT */

#define __raw_writeb __raw_writeb
static inline void __raw_writeb(u8 value, volatile void __iomem *addr)
{
	int ret;

	ret = gflux_host_iomem_access(addr, &value, sizeof(value), 1);
	WARN(ret, "error writing iomem %p", addr);
}

#define __raw_writew __raw_writew
static inline void __raw_writew(u16 value, volatile void __iomem *addr)
{
	int ret;

	ret = gflux_host_iomem_access(addr, &value, sizeof(value), 1);
	WARN(ret, "error writing iomem %p", addr);
}

#define __raw_writel __raw_writel
static inline void __raw_writel(u32 value, volatile void __iomem *addr)
{
	int ret;

	ret = gflux_host_iomem_access(addr, &value, sizeof(value), 1);
	WARN(ret, "error writing iomem %p", addr);
}

#ifdef CONFIG_64BIT
#define __raw_writeq __raw_writeq
static inline void __raw_writeq(u64 value, volatile void __iomem *addr)
{
	int ret;

	ret = gflux_host_iomem_access(addr, &value, sizeof(value), 1);
	WARN(ret, "error writing iomem %p", addr);
}
#endif /* CONFIG_64BIT */

#define ioremap ioremap
static inline void __iomem *ioremap(phys_addr_t offset, size_t size)
{
	return (void __iomem *)gflux_host_ioremap(offset, size);
}

static inline void __iounmap(void __iomem *addr)
{
	// No-op according to ioremap implementation.
}
#define iounmap __iounmap
#else
/* The host grants page-isolated device registers. MSI-X and mixed device control
 * views use unmapped low-MMIO cookies; tables require DWORD accesses.
 */
#define ioremap ioremap
void __iomem *ioremap(phys_addr_t offset, size_t size);
#define iounmap iounmap
void iounmap(volatile void __iomem *addr);
bool gflux_mmio_pfn_allowed(phys_addr_t physical);
u32 gflux_mmio_read(const volatile void __iomem *address, unsigned int width);
void gflux_mmio_write(u32 value, volatile void __iomem *address, unsigned int width);
u32 gflux_msix_read(const volatile void __iomem *address);
void gflux_msix_write(u32 value, volatile void __iomem *address);
static inline bool gflux_mmio_cookie(const volatile void __iomem *address)
{
	return (unsigned long)address >= 0xc0000000UL &&
	       (unsigned long)address < 0x100000000UL;
}
/* Device control cookies also service mlx5 byte/word health registers. */
#define __raw_readb __raw_readb
static inline u8 __raw_readb(const volatile void __iomem *address)
{
	return unlikely(gflux_mmio_cookie(address)) ? gflux_mmio_read(address, 1) :
		*(const volatile u8 __force *)address;
}
#define __raw_readw __raw_readw
static inline u16 __raw_readw(const volatile void __iomem *address)
{
	return unlikely(gflux_mmio_cookie(address)) ? gflux_mmio_read(address, 2) :
		*(const volatile u16 __force *)address;
}
#define __raw_writeb __raw_writeb
static inline void __raw_writeb(u8 value, volatile void __iomem *address)
{
	if (unlikely(gflux_mmio_cookie(address))) gflux_mmio_write(value, address, 1);
	else *(volatile u8 __force *)address = value;
}
#define __raw_writew __raw_writew
static inline void __raw_writew(u16 value, volatile void __iomem *address)
{
	if (unlikely(gflux_mmio_cookie(address))) gflux_mmio_write(value, address, 2);
	else *(volatile u16 __force *)address = value;
}
#define __raw_readl __raw_readl
static inline u32 __raw_readl(const volatile void __iomem *address)
{
	if (unlikely(gflux_mmio_cookie(address)))
		return gflux_msix_read(address);
	return *(const volatile u32 __force *)address;
}
#define __raw_writel __raw_writel
static inline void __raw_writel(u32 value, volatile void __iomem *address)
{
	if (unlikely(gflux_mmio_cookie(address)))
		gflux_msix_write(value, address);
	else
		*(volatile u32 __force *)address = value;
}
#endif
#define ARCH_HAS_VALID_PHYS_ADDR_RANGE
extern int valid_phys_addr_range(phys_addr_t addr, size_t size);
extern int valid_mmap_phys_addr_range(unsigned long pfn, size_t size);

#include <asm-generic/io.h>

#endif
