# SPDX-License-Identifier: GPL-2.0
# Linux 6.6 API adapters are selected by the source tree.
core-y += arch/gflux/versions/6.6/

GFLUX_VDSO_CLOCK_SOURCE := $(srctree)/arch/x86/entry/vdso/vclock_gettime.c
GFLUX_VDSO_LDS := $(srctree)/arch/gflux/arch/x86/kernel/vdso/vdso.lds
export GFLUX_VDSO_CLOCK_SOURCE GFLUX_VDSO_LDS

GFLUX_NATIVE_SYSCALL_TABLE := $(GFLUX_ROOT)/kernel/arch/gflux/arch/x86/kernel/syscalls/syscall_64.tbl
export GFLUX_NATIVE_SYSCALL_TABLE

GFLUX_MONITOR_SYSCALL_TABLE := $(GFLUX_ROOT)/kernel/arch/gflux/kernel/syscalls/syscall_64.tbl
export GFLUX_MONITOR_SYSCALL_TABLE
