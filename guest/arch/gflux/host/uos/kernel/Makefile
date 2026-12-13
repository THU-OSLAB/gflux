extra-y := vmlinux.lds

# Keep the existing link/initcall order while exposing all core objects here.
obj-y = setup.o \
	exec.o \
	reboot.o \
	exception.o

obj-y += image.o
obj-y += platform.o irq.o ../../../kernel/

obj-$(CONFIG_SMP) += smpboot.o topology.o

obj-y += entry.o process.o ptrace.o
obj-y += timer.o strlen_64.o
