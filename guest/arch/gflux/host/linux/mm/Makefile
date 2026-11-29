obj-y := bootmem.o mmap.o
obj-y += mmu.o aspace.o
CFLAGS_aspace.o += -I$(src)/..
obj-$(CONFIG_GFLUX_HOST_LINUX_FAULT_REPAIR) += projection.o
obj-$(CONFIG_NUMA) += numa.o
obj-$(CONFIG_GFLUX_FORK_STATS) += fork_stats.o
