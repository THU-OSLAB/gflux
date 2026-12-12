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
obj-$(CONFIG_PROC_FS) += cpuinfo.o
obj-$(CONFIG_COREDUMP) += elfcore.o
