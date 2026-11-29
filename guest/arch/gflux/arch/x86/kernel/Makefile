obj-y += entry.o process.o match.o setup.o syscalls.o signal.o extable.o
obj-y += runtime.o misc.o elf.o profile.o vdso/
obj-$(CONFIG_MODULES) += module.o

obj-y += crypto/

obj-y += lib/

obj-$(CONFIG_SMP) += percpu.o

obj-y += irq.o

obj-$(CONFIG_X86_TSC) += tsc.o

# Reuse Linux 6.6's names, using the Flux copy of the feature definitions.
obj-$(CONFIG_PROC_FS) += capflags.o
CFLAGS_capflags.o += -include $(srctree)/arch/gflux/arch/x86/include/asm/x86/cpufeatures.h

quiet_cmd_flux_mkcapflags = MKCAP   $@
      cmd_flux_mkcapflags = $(CONFIG_SHELL) $(GFLUX_ROOT)/guest/arch/gflux/scripts/mkcapflags.sh $@ $^

$(obj)/capflags.c: $(srctree)/arch/gflux/arch/x86/include/asm/x86/cpufeatures.h \
		 $(srctree)/arch/x86/include/asm/vmxfeatures.h \
		 $(GFLUX_ROOT)/guest/arch/gflux/scripts/mkcapflags.sh FORCE
	$(call if_changed,flux_mkcapflags)
targets += capflags.c
