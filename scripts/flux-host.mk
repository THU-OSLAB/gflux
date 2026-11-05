# The native execution backend uses Linux host interfaces.
FLUX_HOST ?= linux
ifneq ($(FLUX_HOST),linux)
$(error Unsupported FLUX_HOST '$(FLUX_HOST)'; expected linux)
endif
export FLUX_HOST
