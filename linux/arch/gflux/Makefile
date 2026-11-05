# SPDX-License-Identifier: GPL-2.0
# ARCH is always gflux. ISA and privileged services select implementation
# fragments within this architecture, including Kconfig and header ownership.
FLUX_ARCH ?= $(if $(GFLUX_ARCH),$(GFLUX_ARCH),$(if $(filter y,$(CONFIG_RISCV)),riscv,x86))
include $(srctree)/../scripts/backends.mk

export GFLUX_PLATFORM
include $(srctree)/arch/gflux/backends/$(GFLUX_PLATFORM)/build.mk
