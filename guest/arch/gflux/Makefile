# SPDX-License-Identifier: GPL-2.0
GFLUX_ROOT ?= $(abspath $(srctree)/../..)
include $(GFLUX_ROOT)/scripts/kernel-paths.mk

core-y += arch/gflux/mm/ arch/gflux/vdso/ arch/gflux/kernel/ arch/gflux/lib/ arch/gflux/fs/
core-$(CONFIG_GFLUX_NET) += arch/gflux/net/
core-$(CONFIG_GFLUX_BLOCK) += arch/gflux/blk/
core-y += arch/x86/crypto/

GFLUX_VDSO_CLOCK_SOURCE := $(srctree)/arch/x86/entry/vdso/common/vclock_gettime.c
GFLUX_VDSO_LDS := $(srctree)/arch/gflux/vdso/vdso.lds
export GFLUX_VDSO_CLOCK_SOURCE GFLUX_VDSO_LDS

# Prefer gflux headers over the x86 defaults.
LINUXINCLUDE := -I$(srctree)/arch/gflux/include \
	-I$(objtree)/arch/gflux/include/generated \
	-I$(srctree)/arch/gflux/include/uapi \
	-I$(objtree)/arch/gflux/include/generated/uapi \
	-I$(srctree)/arch/x86/include \
	-I$(srctree)/arch/x86/include/uapi \
	$(filter-out -I$(srctree)/arch/gflux/include \
		-I$(objtree)/arch/gflux/include/generated \
		-I$(srctree)/arch/gflux/include/uapi \
		-I$(objtree)/arch/gflux/include/generated/uapi,$(LINUXINCLUDE))

archheaders:
	$(Q)$(MAKE) $(build)=arch/gflux/syscalls all

# x86-64 ABI and compiler constraints for the userspace guest image.
UTS_MACHINE := x86_64
KBUILD_CFLAGS_MODULE += -fno-pic -fno-PIE -mcmodel=large
KBUILD_CFLAGS += -mno-sse -mno-mmx -mno-sse2 -mno-3dnow -mno-avx

# Public gflux ABI headers are shared with the runtime and host module.
KBUILD_CPPFLAGS += -I$(GFLUX_ROOT)/abi/include
KBUILD_CFLAGS += -fno-builtin

KBUILD_CFLAGS += -fPIC

# The guest runs in the host's high user window. Keep GOT references
# relative to the image even when the final link can resolve them.
LDFLAGS_vmlinux += -static --no-relax

all: vmlinux

# Repository-owned headers referenced from the kernel trees.
KBUILD_CPPFLAGS += -I$(GFLUX_ROOT)
