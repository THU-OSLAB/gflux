extra-y := vmlinux.lds

KASAN_SANITIZE_init.o := n
KASAN_SANITIZE_stacktrace.o := n

obj-y = setup.o \
	exec.o \
	time.o \
	reboot.o \
	proc_maps.o

obj-y += fault.o

obj-y += stacktrace.o


obj-$(CONFIG_GFLUX_RUNC) += execd.o

obj-$(CONFIG_SMP) += smpboot.o


obj-y += guest_image.o timer.o

obj-y += host_dev.o host_irq.o host_time.o task.o io.o host_fs.o console.o
obj-y += host_syscall.o host_signal.o host_cpu.o irq_stack.o irq_context.o
obj-$(CONFIG_GFLUX_ELASTIC_MEMORY) += elastic.o
obj-$(CONFIG_GFLUX_ELASTIC_MIGRATION) += elastic_policy.o

# Private upstream headers belong to the selected kernel source tree.
CFLAGS_console.o += -I$(srctree)
CFLAGS_elastic.o += -I$(srctree)

obj-y += entry.o process.o cpu_match.o cpu_setup.o syscall.o signal.o extable.o
obj-y += runtime.o cpuinfo.o atomic_linkage.o elf.o ../vdso/
obj-$(CONFIG_MODULES) += module.o

obj-y += ../../../crypto/

obj-y += ../../../lib/

obj-$(CONFIG_SMP) += percpu.o

obj-y += irq.o

obj-$(CONFIG_X86_TSC) += tsc.o

# Reuse Linux 6.6's names, using the gflux copy of the feature definitions.
obj-$(CONFIG_PROC_FS) += capflags.o
CFLAGS_capflags.o += -include $(srctree)/arch/gflux/include/asm/cpufeatures.h

quiet_cmd_gflux_mkcapflags = MKCAP   $@
      cmd_gflux_mkcapflags = $(CONFIG_SHELL) $(GFLUX_ROOT)/guest/arch/gflux/scripts/mkcapflags.sh $@ $^

$(obj)/capflags.c: $(srctree)/arch/gflux/include/asm/cpufeatures.h \
		 $(srctree)/arch/x86/include/asm/vmxfeatures.h \
		 $(GFLUX_ROOT)/guest/arch/gflux/scripts/mkcapflags.sh FORCE
	$(call if_changed,gflux_mkcapflags)
targets += capflags.c
