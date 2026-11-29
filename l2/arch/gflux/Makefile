# SPDX-License-Identifier: GPL-2.0
# ARCH is always gflux: one ISA (x86) and one L1 implementation, selected by
# GFLUX_L1 before Kconfig so the configuration, headers and Kbuild agree.
GFLUX_ROOT ?= $(abspath $(srctree)/../..)
include $(GFLUX_ROOT)/scripts/kernel-paths.mk
include $(GFLUX_ROOT)/scripts/l1.mk

core-y += arch/gflux/

GFLUX_VDSO_CLOCK_SOURCE := $(srctree)/arch/x86/entry/vdso/common/vclock_gettime.c
GFLUX_VDSO_LDS := $(srctree)/arch/gflux/vdso.lds
GFLUX_NATIVE_SYSCALL_TABLE := $(GFLUX_ROOT)/l2/arch/gflux/native-syscalls.tbl
GFLUX_UOS_SYSCALL_TABLE := $(GFLUX_ROOT)/l2/arch/gflux/uos-syscalls.tbl
export GFLUX_VDSO_CLOCK_SOURCE GFLUX_VDSO_LDS
export GFLUX_NATIVE_SYSCALL_TABLE GFLUX_UOS_SYSCALL_TABLE

export GFLUX_L1
include $(srctree)/arch/gflux/l1/$(GFLUX_L1)/build.mk

# Repository-owned headers referenced from the kernel trees.
KBUILD_CPPFLAGS += -I$(GFLUX_ROOT)
