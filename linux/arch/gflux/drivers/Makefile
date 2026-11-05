obj-$(CONFIG_BLK_DEV_SPDK)	+= spdk/
obj-$(CONFIG_NET_DEV_FNET)	+= fnet/
obj-$(CONFIG_GFLUX_CONSOLE_TTY) += hvc.o
CFLAGS_hvc.o += -I$(srctree)/drivers/tty/hvc
obj-$(CONFIG_PCI) += pci.o dma.o
obj-$(CONFIG_PCI_MSI) += irq.o
obj-y += mmio.o
