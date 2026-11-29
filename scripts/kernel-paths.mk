# The LibOS kernel has a single source tree; no version selection is needed.
GFLUX_ROOT ?= $(abspath $(dir $(lastword $(MAKEFILE_LIST)))/..)
GFLUX_LINUX_SOURCE := $(GFLUX_ROOT)/l2/linux
GFLUX_ARCH_SOURCE := $(GFLUX_ROOT)/l2/arch/gflux
GFLUX_KERNEL_PATCHES := $(GFLUX_ROOT)/l2/patches
export GFLUX_ROOT GFLUX_LINUX_SOURCE GFLUX_ARCH_SOURCE GFLUX_KERNEL_PATCHES
