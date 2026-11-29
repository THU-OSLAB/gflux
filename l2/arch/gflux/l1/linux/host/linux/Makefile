obj-y += host_dev.o irq.o time.o task.o io.o host_fs.o console.o
obj-y += arch/$(FLUX_ARCH)/
obj-$(CONFIG_GFLUX_ELASTIC_MEMORY) += elastic.o
obj-$(CONFIG_GFLUX_ELASTIC_MIGRATION) += elastic-policy.o

# Private upstream headers belong to the selected kernel source tree.
CFLAGS_console.o += -I$(srctree)
CFLAGS_elastic.o += -I$(srctree)
