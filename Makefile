# One source tree, with the host implementation selected by GFLUX_HOST.
.DEFAULT_GOAL := all
include scripts/kernel-paths.mk
include scripts/host.mk

.PHONY: help info check-workspace
help:
	@echo 'gFlux: make [build|check|run|kmod] GFLUX_HOST=linux|uos'
	@echo 'host: linux (guest process plus host module), uos (privileged guest kernel)'
	@echo 'Native output: build/$(GFLUX_HOST); override BUILD_DIR if needed.'
	@echo 'Run: make run ... RUN_ARGS="run --config BOOT_JSON"'

info:
	@echo 'GFLUX_HOST=$(GFLUX_HOST)'
	@echo 'Build directory: $(BUILD_DIR)'
	@echo 'Linux source: $(GFLUX_LINUX_SOURCE)'
	@echo 'host implementation: $(GFLUX_HOST)'

check-workspace:
	python3 tests/unit/test-workspace.py

ifeq ($(GFLUX_HOST),uos)
include scripts/uos.mk
check: check-workspace
else
include scripts/linux.mk
endif
