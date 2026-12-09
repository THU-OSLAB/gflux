extra-y := vmlinux.lds

# Keep the existing link/initcall order while exposing all core objects here.
obj-y = setup.o \
	exec.o \
	stacktrace.o \
	reboot.o \
	exception.o \
	../vdso/

obj-y += image.o
obj-y += platform.o irq.o fpu.o ../../../kernel/

obj-$(CONFIG_MODULES) += module.o

obj-$(CONFIG_SMP) += smpboot.o topology.o

obj-y += entry.o process.o cpu.o ptrace.o signal.o extable.o
obj-$(CONFIG_SMP) += percpu.o
obj-y += tsc.o

# Reuse Linux 6.6's names, using the gflux copy of the feature definitions.
obj-$(CONFIG_PROC_FS) += capflags.o proc_cpuinfo.o
CFLAGS_capflags.o += -include $(srctree)/arch/gflux/include/asm/cpufeatures.h

quiet_cmd_gflux_mkcapflags = MKCAP   $@
      cmd_gflux_mkcapflags = $(CONFIG_SHELL) $(GFLUX_ROOT)/guest/arch/gflux/scripts/mkcapflags.sh $@ $^

$(obj)/capflags.c: $(srctree)/arch/gflux/include/asm/cpufeatures.h \
		 $(srctree)/arch/x86/include/asm/vmxfeatures.h \
		 $(GFLUX_ROOT)/guest/arch/gflux/scripts/mkcapflags.sh FORCE
	$(call if_changed,gflux_mkcapflags)
targets += capflags.c

obj-y += timer.o strlen_64.o
