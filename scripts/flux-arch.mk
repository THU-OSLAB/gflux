# The LibOS architecture is gflux; GFLUX_ARCH/FLUX_ARCH select its ISA.
FLUX_ARCH ?= $(if $(GFLUX_ARCH),$(GFLUX_ARCH),x86)
ifneq ($(strip $(GFLUX_ARCH)),)
ifneq ($(GFLUX_ARCH),$(FLUX_ARCH))
$(error GFLUX_ARCH and FLUX_ARCH select different ISAs)
endif
endif
ifeq ($(filter $(FLUX_ARCH),x86 riscv),)
$(error Unsupported FLUX_ARCH '$(FLUX_ARCH)'; expected x86 or riscv)
endif
GFLUX_ARCH := $(FLUX_ARCH)
export FLUX_ARCH GFLUX_ARCH
