obj-y := bootmem.o mmap.o
ifeq ($(CONFIG_GFLUX_UPF_MM),y)
obj-y += upf_pgtable.o upf_mmu.o upf_tlb.o upf_fault.o upf_anon.o
else
obj-y += mmu.o
endif
obj-$(CONFIG_GFLUX_HOST_FAULT_REPAIR) += projection.o
obj-$(CONFIG_NUMA) += numa.o
obj-$(CONFIG_GFLUX_FAULT_STATS) += fault_stats.o
obj-$(CONFIG_GFLUX_FORK_STATS) += fork_stats.o
