# SPDX-License-Identifier: GPL-2.0
# ARCH is always gflux. ISA and privileged services select implementation
# fragments within this architecture, including Kconfig and header ownership.
FLUX_ARCH ?= $(if $(GFLUX_ARCH),$(GFLUX_ARCH),$(if $(filter y,$(CONFIG_RISCV)),riscv,x86))
GFLUX_ROOT ?= $(abspath $(srctree)/../..)
KERNEL_VERSION ?= $(VERSION).$(PATCHLEVEL)
include $(GFLUX_ROOT)/scripts/kernel-paths.mk
ifneq ($(KERNEL_VERSION),$(VERSION).$(PATCHLEVEL))
$(error KERNEL_VERSION does not match the selected source tree)
endif
include $(GFLUX_ROOT)/scripts/backends.mk
include $(srctree)/arch/gflux/versions/$(KERNEL_VERSION)/Makefile
KBUILD_CPPFLAGS += -I$(srctree)/arch/gflux/versions/$(KERNEL_VERSION)/include

export GFLUX_PLATFORM
include $(srctree)/arch/gflux/backends/$(GFLUX_PLATFORM)/build.mk

# Repository-owned selftests are outside each upstream tree.
KBUILD_CPPFLAGS += -I$(GFLUX_ROOT)
