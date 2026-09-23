# SPDX-License-Identifier: GPL-2.0
# Kernel selftests only. Other project tests are built by host-side harnesses.
obj-y += fault.o fault_probe.o
obj-$(CONFIG_PCI) += hostfs.o
obj-$(CONFIG_SMP) += smp.o
obj-$(CONFIG_STACKTRACE) += stacktrace.o
# Private-state tests are included by the tested translation unit under
# CONFIG_GFLUX_SELFTEST, avoiding production exports just for test access.
