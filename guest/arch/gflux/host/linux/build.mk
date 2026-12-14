# SPDX-License-Identifier: GPL-2.0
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
KBUILD_DEFCONFIG := linux_full_defconfig

all: vmlinux
