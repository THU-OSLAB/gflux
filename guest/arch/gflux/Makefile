# SPDX-License-Identifier: GPL-2.0
# ARCH is always gflux: one ISA (x86) and one host implementation, selected by
# GFLUX_HOST before Kconfig so the configuration, headers and Kbuild agree.
GFLUX_ROOT ?= $(abspath $(srctree)/../..)
include $(GFLUX_ROOT)/scripts/kernel-paths.mk
include $(GFLUX_ROOT)/scripts/host.mk

core-y += arch/gflux/

GFLUX_VDSO_CLOCK_SOURCE := $(srctree)/arch/x86/entry/vdso/common/vclock_gettime.c
GFLUX_VDSO_LDS := $(srctree)/arch/gflux/vdso.lds
GFLUX_NATIVE_SYSCALL_TABLE := $(GFLUX_ROOT)/guest/arch/gflux/native-syscalls.tbl
GFLUX_UOS_SYSCALL_TABLE := $(GFLUX_ROOT)/guest/arch/gflux/uos-syscalls.tbl
export GFLUX_VDSO_CLOCK_SOURCE GFLUX_VDSO_LDS
export GFLUX_NATIVE_SYSCALL_TABLE GFLUX_UOS_SYSCALL_TABLE

export GFLUX_HOST
include $(srctree)/arch/gflux/host/$(GFLUX_HOST)/build.mk

# Repository-owned headers referenced from the kernel trees.
KBUILD_CPPFLAGS += -I$(GFLUX_ROOT)
