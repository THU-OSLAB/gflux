extra-y := vmlinux.lds

KASAN_SANITIZE_init.o := n
KASAN_SANITIZE_stacktrace.o := n

obj-y = setup.o \
	exec.o \
	time.o \
	reboot.o \
	proc_maps.o

ifneq ($(CONFIG_GFLUX_UPF_MM),y)
obj-y += fault.o
endif

# RV64 has a CFA-based frame layout and supplies its own unwinder.
ifneq ($(FLUX_ARCH),riscv)
obj-y += stacktrace.o
endif

obj-$(CONFIG_X86_64) += vdso.o

obj-$(CONFIG_GFLUX_RUNC) += execd.o

obj-$(CONFIG_SMP) += smpboot.o

obj-$(CONFIG_GFLUX_MPK) += uaccess.o
obj-$(CONFIG_GFLUX_RISCV_MPK) += uaccess.o

obj-y += native_api.o
