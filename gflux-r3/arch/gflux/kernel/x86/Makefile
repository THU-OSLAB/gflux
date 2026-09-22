obj-y += entry.o process.o match.o setup.o syscalls.o signal.o extable.o
obj-y += gflux_irq.o

obj-y += crypto/

obj-y += lib/

obj-$(CONFIG_SMP) += percpu.o

obj-y += uintr.o timer-uintr.o
ifneq ($(filter y,$(CONFIG_GFLUX_MPK) $(CONFIG_GFLUX_EXECUTABLE)),)
obj-y += uaccess.o
endif

obj-$(CONFIG_X86_TSC) += tsc.o

# Reuse Linux 6.6's names, using the gFlux copy of the feature definitions.
obj-$(CONFIG_PROC_FS) += capflags.o
CFLAGS_capflags.o += -include $(srctree)/arch/gflux/include/asm/x86/cpufeatures.h

quiet_cmd_gflux_mkcapflags = MKCAP   $@
      cmd_gflux_mkcapflags = $(CONFIG_SHELL) $(srctree)/arch/x86/kernel/cpu/mkcapflags.sh $@ $^

$(obj)/capflags.c: $(srctree)/arch/gflux/include/asm/x86/cpufeatures.h \
		 $(srctree)/arch/x86/include/asm/vmxfeatures.h \
		 $(srctree)/arch/x86/kernel/cpu/mkcapflags.sh FORCE
	$(call if_changed,gflux_mkcapflags)
targets += capflags.c

# Use native decoder headers only for the objects that need them. Kbuild keeps
# gFlux architecture headers first in the search path.
gflux-x86-includes := -I$(srctree)/arch/x86/include
CFLAGS_xol.o += $(gflux-x86-includes)
CFLAGS_xol-insn.o += $(gflux-x86-includes)
CFLAGS_xol-inat.o += $(gflux-x86-includes)
CFLAGS_ioport.o += $(gflux-x86-includes)
CFLAGS_guest_rewrite.o += $(gflux-x86-includes)

# Native Linux 6.6 instruction analysis shared by the MPK fault adapters.
obj-$(CONFIG_GFLUX_MPK) += xol.o
ifneq ($(filter y,$(CONFIG_GFLUX_MPK) $(CONFIG_GFLUX_EXECUTABLE)),)
obj-y += xol-insn.o xol-inat.o
endif
obj-$(CONFIG_GFLUX_EXECUTABLE) += guest_rewrite.o

quiet_cmd_gflux_xol_core = GEN     $@
      cmd_gflux_xol_core = $(PYTHON3) $(srctree)/arch/gflux/kernel/x86/gen-xol-core.py $(srctree)/arch/x86/kernel/uprobes.c $@

$(obj)/xol-core.inc: $(srctree)/arch/x86/kernel/uprobes.c $(srctree)/arch/gflux/kernel/x86/gen-xol-core.py FORCE
	$(call if_changed,gflux_xol_core)
$(obj)/xol.o: $(obj)/xol-core.inc

targets += xol-core.inc inat-tables.c xol-insn.o xol-inat.o
quiet_cmd_gflux_inat = GEN     $@
      cmd_gflux_inat = $(AWK) -f $(srctree)/arch/x86/tools/gen-insn-attr-x86.awk $(srctree)/arch/x86/lib/x86-opcode-map.txt > $@
$(obj)/inat-tables.c: $(srctree)/arch/x86/lib/x86-opcode-map.txt $(srctree)/arch/x86/tools/gen-insn-attr-x86.awk FORCE
	$(call if_changed,gflux_inat)
$(obj)/xol-insn.o: $(srctree)/arch/x86/lib/insn.c FORCE
	$(call if_changed_rule,cc_o_c)
$(obj)/xol-inat.o: $(srctree)/arch/x86/lib/inat.c $(obj)/inat-tables.c FORCE
	$(call if_changed_rule,cc_o_c)
CFLAGS_xol-inat.o += -I$(obj)

# Existing Linux 6.6 I/O permission state, with gFlux fault-based execution.
obj-$(CONFIG_GFLUX_MPK) += ioport.o
quiet_cmd_gflux_ioport_core = GEN     $@
      cmd_gflux_ioport_core = $(PYTHON3) $(srctree)/arch/gflux/kernel/x86/gen-ioport-core.py $(srctree)/arch/x86/kernel/ioport.c $@
$(obj)/ioport-core.inc: $(srctree)/arch/x86/kernel/ioport.c $(srctree)/arch/gflux/kernel/x86/gen-ioport-core.py FORCE
	$(call if_changed,gflux_ioport_core)
$(obj)/ioport.o: $(obj)/ioport-core.inc
targets += ioport-core.inc
