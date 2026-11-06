ifeq ($(CONFIG_GFLUX_HOST),y)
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
obj-y += platform.o runtime.o return.o irq.o fpu.o timer.o idle.o
CFLAGS_idle.o += -I$(srctree)/kernel/sched
obj-$(CONFIG_PROC_FS) += instance.o
obj-$(CONFIG_GFLUX_BOOT_PROFILE) += boot_profile.o
obj-$(CONFIG_GFLUX_CPU_STATS) += cpu_stats.o
obj-$(CONFIG_GFLUX_COPY_BENCH) += copy_bench.o copy_bench_asm.o
obj-$(CONFIG_GFLUX_PATH_STATS) += path_stats.o

obj-$(CONFIG_MODULES) += module.o

obj-$(CONFIG_SMP) += smpboot.o topology.o

obj-y += entry.o process.o cpu.o syscall.o ptrace.o signal.o extable.o uaccess.o
obj-$(CONFIG_SMP) += percpu.o
obj-$(CONFIG_X86_TSC) += tsc.o

# Reuse Linux 6.6's names, using the gFlux copy of the feature definitions.
obj-$(CONFIG_PROC_FS) += capflags.o proc_cpuinfo.o
CFLAGS_capflags.o += -include $(srctree)/arch/gflux/include/asm/cpufeatures.h

quiet_cmd_gflux_mkcapflags = MKCAP   $@
      cmd_gflux_mkcapflags = $(CONFIG_SHELL) $(GFLUX_ROOT)/kernel/arch/gflux/scripts/mkcapflags.sh $@ $^

$(obj)/capflags.c: $(srctree)/arch/gflux/include/asm/cpufeatures.h \
		 $(srctree)/arch/x86/include/asm/vmxfeatures.h \
		 $(GFLUX_ROOT)/kernel/arch/gflux/scripts/mkcapflags.sh FORCE
	$(call if_changed,gflux_mkcapflags)
targets += capflags.c

# Use native decoder headers only for the objects that need them. Kbuild keeps
# gFlux architecture headers first in the search path.
gflux-x86-includes := -I$(srctree)/arch/x86/include
CFLAGS_xol.o += $(gflux-x86-includes)
CFLAGS_xol-insn.o += $(gflux-x86-includes)
CFLAGS_xol-inat.o += $(gflux-x86-includes)
CFLAGS_ioport.o += $(gflux-x86-includes)
CFLAGS_rewrite.o += $(gflux-x86-includes)

# Native Linux 6.6 instruction analysis shared by the MPK fault adapters.
obj-$(CONFIG_GFLUX_MPK) += xol.o
obj-y += xol-insn.o xol-inat.o
obj-y += rewrite.o

quiet_cmd_gflux_xol_core = GEN     $@
      cmd_gflux_xol_core = $(PYTHON3) $(srctree)/arch/gflux/kernel/gen-xol-core.py $(srctree)/arch/x86/kernel/uprobes.c $@

$(obj)/xol-core.inc: $(wildcard $(srctree)/arch/x86/lib/insn-eval.c) $(GFLUX_ROOT)/kernel/arch/gflux/versions/$(KERNEL_VERSION)/xol.py $(srctree)/arch/x86/kernel/uprobes.c $(srctree)/arch/gflux/kernel/gen-xol-core.py FORCE
	$(call if_changed,gflux_xol_core)
$(obj)/xol.o: $(obj)/xol-core.inc

targets += xol-core.inc inat-tables.c xol-insn.o xol-inat.o
quiet_cmd_gflux_inat = GEN     $@
      cmd_gflux_inat = $(AWK) -f $(srctree)/arch/x86/tools/gen-insn-attr-x86.awk $(srctree)/arch/x86/lib/x86-opcode-map.txt > $@
$(obj)/inat-tables.c: $(srctree)/arch/x86/lib/x86-opcode-map.txt $(srctree)/arch/x86/tools/gen-insn-attr-x86.awk FORCE
	$(call if_changed,gflux_inat)
$(obj)/xol-insn.o: $(srctree)/arch/x86/lib/insn.c FORCE
	$(call if_changed_rule,cc_o_c)
$(obj)/xol-inat.o: $(srctree)/arch/x86/lib/inat.c $(obj)/inat-tables.c
CFLAGS_xol-inat.o += -I$(obj) -I$(srctree)

# Decode denied application I/O instructions in the MPK fault adapter.
obj-y += ioport.o


ifeq ($(CONFIG_GFLUX_SELFTEST),y)
include $(GFLUX_ROOT)/tests/libos/Makefile
endif

endif
