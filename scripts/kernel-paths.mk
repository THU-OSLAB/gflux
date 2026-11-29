# The guest kernel has a single source tree; no version selection is needed.
GFLUX_ROOT ?= $(abspath $(dir $(lastword $(MAKEFILE_LIST)))/..)
GFLUX_LINUX_SOURCE := $(GFLUX_ROOT)/guest/linux
GFLUX_ARCH_SOURCE := $(GFLUX_ROOT)/guest/arch/gflux
GFLUX_KERNEL_PATCHES := $(GFLUX_ROOT)/guest/patches
export GFLUX_ROOT GFLUX_LINUX_SOURCE GFLUX_ARCH_SOURCE GFLUX_KERNEL_PATCHES
