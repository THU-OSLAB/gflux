# SPDX-License-Identifier: GPL-2.0
# Linux 7.2 API adapters are selected by the source tree.

core-y += arch/gflux/versions/7.2/

GFLUX_VDSO_CLOCK_SOURCE := $(srctree)/arch/x86/entry/vdso/common/vclock_gettime.c
GFLUX_VDSO_LDS := $(srctree)/arch/gflux/versions/7.2/vdso.lds
export GFLUX_VDSO_CLOCK_SOURCE GFLUX_VDSO_LDS

GFLUX_NATIVE_SYSCALL_TABLE := $(GFLUX_ROOT)/kernel/arch/gflux/versions/7.2/native-syscalls.tbl
export GFLUX_NATIVE_SYSCALL_TABLE

GFLUX_MONITOR_SYSCALL_TABLE := $(GFLUX_ROOT)/kernel/arch/gflux/versions/7.2/monitor-syscalls.tbl
export GFLUX_MONITOR_SYSCALL_TABLE
