# Kernel versions choose independent source and output trees, never Kconfig.
GFLUX_ROOT ?= $(abspath $(dir $(lastword $(MAKEFILE_LIST)))/..)
KERNEL_VERSION ?= 6.6
ifneq ($(words $(KERNEL_VERSION)),1)
$(error Select exactly one KERNEL_VERSION)
endif
ifeq ($(filter $(KERNEL_VERSION),6.6 7.2),)
$(error KERNEL_VERSION must be 6.6 or 7.2)
endif
GFLUX_KERNEL_SERIES := $(KERNEL_VERSION)
GFLUX_LINUX_SOURCE := $(GFLUX_ROOT)/kernel/linux-$(KERNEL_VERSION)
GFLUX_ARCH_SOURCE := $(GFLUX_ROOT)/kernel/arch/gflux
GFLUX_KERNEL_PATCHES := $(GFLUX_ROOT)/kernel/patches/$(KERNEL_VERSION)
export KERNEL_VERSION GFLUX_KERNEL_SERIES GFLUX_ROOT GFLUX_LINUX_SOURCE GFLUX_ARCH_SOURCE GFLUX_KERNEL_PATCHES
