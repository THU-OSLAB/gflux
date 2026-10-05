# SPDX-License-Identifier: GPL-2.0
# Kernel selftests only; application and host ABI probes stay in project tests/.
obj-y += fault.o fault_probe.o syscall.o
obj-$(CONFIG_RSEQ) += rseq.o
obj-$(CONFIG_PCI) += hostfs.o
obj-$(CONFIG_SMP) += smp.o
obj-$(CONFIG_GFLUX_IPI_BENCH) += perf/ipi.o
obj-$(CONFIG_STACKTRACE) += stacktrace.o
# Private-state tests are included by the tested translation unit under
# CONFIG_GFLUX_SELFTEST, avoiding production exports just for test access.
