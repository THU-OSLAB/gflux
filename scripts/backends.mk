# Backend, instruction set and native MM transport are independent axes.
include $(dir $(lastword $(MAKEFILE_LIST)))flux-arch.mk
ifneq ($(words $(FLUX_ARCH)),1)
$(error Select exactly one GFLUX_ARCH)
endif

flux_false := 0 n N no NO false FALSE
flux_enabled = $(filter-out $(flux_false),$(strip $(1)))
backend_request := $(strip $(if $(GFLUX_BACKEND),$(GFLUX_BACKEND),$(FLUX_BACKEND)))
ifeq ($(backend_request),)
backend_request := $(if $(filter y,$(CONFIG_GFLUX_HOST)),linux,$(if $(filter riscv,$(FLUX_ARCH)),linux,monitor))
endif
ifeq ($(filter $(backend_request),linux monitor guest kmod umm),)
$(error Unsupported GFLUX_BACKEND '$(backend_request)'; expected linux or monitor)
endif
ifneq ($(words $(backend_request)),1)
$(error Select exactly one GFLUX_BACKEND)
endif

selected_backend := $(if $(filter guest monitor,$(backend_request)),monitor,linux)
selected_mm := $(strip $(if $(GFLUX_MM),$(GFLUX_MM),$(if $(filter kmod umm,$(backend_request)),$(backend_request),$(if $(call flux_enabled,$(UPF_MM)),umm,kmod))))
ifneq ($(filter kmod umm,$(backend_request)),)
ifneq ($(strip $(GFLUX_MM)),)
ifneq ($(backend_request),$(GFLUX_MM))
$(error The legacy backend selection disagrees with GFLUX_MM)
endif
endif
endif
ifneq ($(strip $(GFLUX_BACKEND)),)
ifneq ($(strip $(FLUX_BACKEND)),)
ifneq ($(if $(filter guest monitor,$(FLUX_BACKEND)),monitor,linux),$(selected_backend))
$(error GFLUX_BACKEND and FLUX_BACKEND select different backends)
endif
endif
endif

override GFLUX_BACKEND := $(selected_backend)
GFLUX_PLATFORM := $(selected_backend)
ifeq ($(selected_backend),monitor)
ifneq ($(FLUX_ARCH),x86)
$(error The monitor backend currently requires GFLUX_ARCH=x86)
endif
ifneq ($(strip $(GFLUX_MM) $(UPF_TLB)),)
$(error GFLUX_MM and UPF_TLB configure only the Linux backend)
endif
ifneq ($(call flux_enabled,$(UPF_MM)),)
$(error UPF_MM requires the Linux UMM backend)
endif
override FLUX_BACKEND := guest
UPF_MM := 0
BUILD_DIR ?= $(GFLUX_ROOT)/build/$(KERNEL_VERSION)
else
ifeq ($(filter $(selected_mm),kmod umm),)
$(error Unsupported GFLUX_MM '$(selected_mm)'; expected kmod or umm)
endif
ifneq ($(words $(selected_mm)),1)
$(error Select exactly one GFLUX_MM)
endif
override GFLUX_MM := $(selected_mm)
override FLUX_BACKEND := $(selected_mm)
FLUX_HOST ?= linux
ifneq ($(FLUX_HOST),linux)
$(error The Linux backend requires FLUX_HOST=linux)
endif
ifeq ($(selected_mm),umm)
ifneq ($(FLUX_ARCH),riscv)
$(error GFLUX_MM=umm requires GFLUX_ARCH=riscv)
endif
ifneq ($(filter $(flux_false),$(UPF_MM) $(MPK)),)
$(error GFLUX_MM=umm requires UPF_MM=1 MPK=1)
endif
UPF_MM := 1
MPK := 1
else
ifneq ($(call flux_enabled,$(UPF_MM)),)
$(error UPF_MM=1 requires GFLUX_MM=umm)
endif
ifneq ($(strip $(UPF_TLB)),)
$(error UPF_TLB requires GFLUX_MM=umm)
endif
UPF_MM := 0
endif
ifeq ($(FLUX_ARCH),riscv)
ifeq ($(origin CROSS_COMPILE),undefined)
ifneq ($(shell uname -m),riscv64)
CROSS_COMPILE := riscv64-linux-gnu-
endif
endif
DIRECT_LIBC ?= 1
RUNC ?= 0
else
RUNC ?= 1
endif
BUILD_DIR ?= $(if $(OUTPUT),$(abspath $(OUTPUT)),$(GFLUX_ROOT)/build/$(KERNEL_VERSION)/$(FLUX_ARCH)-$(selected_mm))
FNET ?= 0
FAST_NET ?= 0
SPDK ?= 0
export CROSS_COMPILE DIRECT_LIBC RUNC FNET FAST_NET SPDK GFLUX_MM
endif
export FLUX_ARCH FLUX_BACKEND FLUX_HOST BUILD_DIR GFLUX_BACKEND GFLUX_PLATFORM
