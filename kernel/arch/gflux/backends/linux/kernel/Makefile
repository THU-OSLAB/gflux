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

obj-$(CONFIG_GFLUX_MPK) += uaccess.o

obj-y += native_api.o timer.o
