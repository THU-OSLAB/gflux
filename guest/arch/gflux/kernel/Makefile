# SPDX-License-Identifier: GPL-2.0
extra-y := vmlinux.lds

obj-y := setup.o time.o reboot.o guest_image.o timer.o
obj-y += console.o agent.o event.o file_io.o
obj-y += host_syscall.o host_signal.o host_entry.o process.o irq.o
obj-y += switcher.o entry.o syscall.o stacktrace.o bug.o
obj-y += signal.o extable.o exception.o tsc.o cpu.o fpu.o
CFLAGS_console.o += -I$(srctree)
obj-$(CONFIG_MODULES) += module.o
obj-$(CONFIG_SMP) += smpboot.o percpu.o
obj-$(CONFIG_PROC_FS) += cpuinfo.o capflags.o
obj-$(CONFIG_COREDUMP) += elfcore.o

# /proc/cpuinfo flag names, generated from the gflux copy of the feature
# definitions with the names Linux x86 uses.
CFLAGS_capflags.o += -include $(srctree)/arch/gflux/include/asm/cpufeatures.h

quiet_cmd_gflux_mkcapflags = MKCAP   $@
      cmd_gflux_mkcapflags = $(CONFIG_SHELL) $(GFLUX_ROOT)/guest/arch/gflux/scripts/mkcapflags.sh $@ $^

$(obj)/capflags.c: $(srctree)/arch/gflux/include/asm/cpufeatures.h \
		 $(srctree)/arch/x86/include/asm/vmxfeatures.h \
		 $(GFLUX_ROOT)/guest/arch/gflux/scripts/mkcapflags.sh FORCE
	$(call if_changed,gflux_mkcapflags)
targets += capflags.c
