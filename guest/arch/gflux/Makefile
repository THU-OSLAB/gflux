# SPDX-License-Identifier: GPL-2.0
# ARCH is always gflux: one ISA (x86) and one host implementation, selected by
# GFLUX_HOST before Kconfig so the configuration, headers and Kbuild agree.
GFLUX_ROOT ?= $(abspath $(srctree)/../..)
include $(GFLUX_ROOT)/scripts/kernel-paths.mk
include $(GFLUX_ROOT)/scripts/host.mk

core-y += arch/gflux/mm/ arch/gflux/vdso/ arch/gflux/host/$(GFLUX_HOST)/
core-y += arch/x86/crypto/

GFLUX_VDSO_CLOCK_SOURCE := $(srctree)/arch/x86/entry/vdso/common/vclock_gettime.c
GFLUX_VDSO_LDS := $(srctree)/arch/gflux/vdso/vdso.lds
export GFLUX_VDSO_CLOCK_SOURCE GFLUX_VDSO_LDS

# Prefer the selected host's extensions, then gflux's architecture headers.
# Generated gflux headers take precedence over the x86 defaults as well.
GFLUX_HOST_INCLUDE := $(srctree)/arch/gflux/host/$(GFLUX_HOST)/include
LINUXINCLUDE := -I$(GFLUX_HOST_INCLUDE) \
	-I$(srctree)/arch/gflux/include \
	-I$(objtree)/arch/gflux/include/generated \
	$(if $(wildcard $(GFLUX_HOST_INCLUDE)/uapi),-I$(GFLUX_HOST_INCLUDE)/uapi) \
	-I$(srctree)/arch/gflux/include/uapi \
	-I$(objtree)/arch/gflux/include/generated/uapi \
	-I$(srctree)/arch/x86/include \
	-I$(srctree)/arch/x86/include/uapi \
	$(filter-out -I$(srctree)/arch/gflux/include \
		-I$(objtree)/arch/gflux/include/generated \
		-I$(srctree)/arch/gflux/include/uapi \
		-I$(objtree)/arch/gflux/include/generated/uapi,$(LINUXINCLUDE))

# Kbuild's default linker script path is for a single implementation per arch.
override KBUILD_LDS := arch/gflux/host/$(GFLUX_HOST)/kernel/vmlinux.lds

archheaders:
	$(Q)$(MAKE) $(build)=arch/gflux/syscalls all

export GFLUX_HOST
include $(srctree)/arch/gflux/host/$(GFLUX_HOST)/build.mk

# Repository-owned headers referenced from the kernel trees.
KBUILD_CPPFLAGS += -I$(GFLUX_ROOT)
