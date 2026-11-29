# L1 is the only build axis: "linux" runs the LibOS in a Linux process,
# "uos" runs it as an L2 kernel on the uos privileged layer.
GFLUX_L1 ?= linux
ifneq ($(words $(GFLUX_L1)),1)
$(error Select exactly one GFLUX_L1)
endif
ifneq ($(filter $(GFLUX_L1),linux uos),$(GFLUX_L1))
$(error Unsupported GFLUX_L1 '$(GFLUX_L1)'; expected linux or uos)
endif
BUILD_DIR ?= $(if $(OUTPUT),$(abspath $(OUTPUT)),$(GFLUX_ROOT)/build/$(GFLUX_L1))
export GFLUX_L1 BUILD_DIR
