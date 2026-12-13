# SPDX-License-Identifier: GPL-2.0
# Guest entry/exit, application system calls, signal handling, exception
# fixups, module loading, stack walking, guest time (TSC calibration,
# clocksource, delay), per-CPU setup, CPU identification, /proc/cpuinfo, FPU
# state and ELF core registers shared by both host implementations. The
# host-specific halves live in host/<host>/kernel.
obj-y := switcher.o entry.o syscall.o stacktrace.o
obj-y += signal.o extable.o exception.o
obj-y += tsc.o time.o cpu.o fpu.o
# The application return path: IRETQ from CPL2 under CONFIG_RING2,
# otherwise the SYSCALL RUN hypercall from CPL3.
ifeq ($(CONFIG_RING2),y)
obj-y += ring2/entry.o
else
obj-y += ring3/entry.o
endif
obj-$(CONFIG_MODULES) += module.o
obj-$(CONFIG_SMP) += percpu.o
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
