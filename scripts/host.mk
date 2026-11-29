# The host implementation is the only build axis: "linux" runs the guest in a Linux process,
# "uos" runs it as a guest kernel on the uos privileged layer.
GFLUX_HOST ?= linux
ifneq ($(words $(GFLUX_HOST)),1)
$(error Select exactly one GFLUX_HOST)
endif
ifneq ($(filter $(GFLUX_HOST),linux uos),$(GFLUX_HOST))
$(error Unsupported GFLUX_HOST '$(GFLUX_HOST)'; expected linux or uos)
endif
BUILD_DIR ?= $(if $(OUTPUT),$(abspath $(OUTPUT)),$(GFLUX_ROOT)/build/$(GFLUX_HOST))
export GFLUX_HOST BUILD_DIR
