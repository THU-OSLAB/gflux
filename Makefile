# One source tree, with the L1 implementation selected by GFLUX_L1.
.DEFAULT_GOAL := all
include scripts/kernel-paths.mk
include scripts/l1.mk

.PHONY: help info check-workspace
help:
	@echo 'gFlux: make [build|check|run|kmod] GFLUX_L1=linux|uos'
	@echo 'L1: linux (LibOS process plus host module), uos (privileged L2 kernel)'
	@echo 'Native output: build/$(GFLUX_L1); override BUILD_DIR if needed.'
	@echo 'Run: make run ... RUN_ARGS="run --config BOOT_JSON"'

info:
	@echo 'GFLUX_L1=$(GFLUX_L1)'
	@echo 'Build directory: $(BUILD_DIR)'
	@echo 'Linux source: $(GFLUX_LINUX_SOURCE)'
	@echo 'L1 implementation: $(GFLUX_L1)'

check-workspace:
	python3 tests/unit/test-workspace.py

ifeq ($(GFLUX_L1),uos)
include scripts/uos.mk
check: check-workspace
else
include scripts/linux.mk
endif
