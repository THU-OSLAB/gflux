ifeq ($(CONFIG_GFLUX_HOST_LINUX),y)
extra-y := vmlinux.lds
else
extra-y := vmlinux.lds

KASAN_SANITIZE_stacktrace.o := n

# Keep the existing link/initcall order while exposing all core objects here.
obj-y = setup.o \
	exec.o \
	stacktrace.o \
	time.o \
	reboot.o \
	proc_maps.o \
	exception.o \
	vdso/

obj-y += image.o calibration.o
obj-y += platform.o runtime.o return.o irq.o fpu.o idle.o
CFLAGS_idle.o += -I$(srctree)/kernel/sched
obj-$(CONFIG_PROC_FS) += instance.o

obj-$(CONFIG_MODULES) += module.o

obj-$(CONFIG_SMP) += smpboot.o topology.o

obj-y += entry.o process.o cpu.o syscall.o ptrace.o signal.o extable.o
obj-$(CONFIG_SMP) += percpu.o
obj-$(CONFIG_X86_TSC) += tsc.o

# Reuse Linux 6.6's names, using the gFlux copy of the feature definitions.
obj-$(CONFIG_PROC_FS) += capflags.o proc_cpuinfo.o
CFLAGS_capflags.o += -include $(srctree)/arch/gflux/include/asm/cpufeatures.h

quiet_cmd_gflux_mkcapflags = MKCAP   $@
      cmd_gflux_mkcapflags = $(CONFIG_SHELL) $(GFLUX_ROOT)/guest/arch/gflux/scripts/mkcapflags.sh $@ $^

$(obj)/capflags.c: $(srctree)/arch/gflux/include/asm/cpufeatures.h \
		 $(srctree)/arch/x86/include/asm/vmxfeatures.h \
		 $(GFLUX_ROOT)/guest/arch/gflux/scripts/mkcapflags.sh FORCE
	$(call if_changed,gflux_mkcapflags)
targets += capflags.c

# Decode denied application I/O instructions with the native decoder headers.
gflux-x86-includes := -I$(srctree)/arch/x86/include
CFLAGS_ioport.o += $(gflux-x86-includes)
obj-y += ioport.o

endif
