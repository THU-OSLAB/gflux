extra-y := vmlinux.lds

obj-y = setup.o time.o reboot.o

obj-$(CONFIG_SMP) += smpboot.o

obj-y += guest_image.o timer.o

obj-y += console.o agent.o event.o file_io.o
obj-y += host_syscall.o host_signal.o

# Private upstream headers belong to the selected kernel source tree.
CFLAGS_console.o += -I$(srctree)

obj-y += entry.o process.o syscall.o

obj-y += ../../../lib/

obj-y += irq.o switcher.o ../../../kernel/
