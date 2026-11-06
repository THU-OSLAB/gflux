# One source tree, with privileged operations selected by backend.
.DEFAULT_GOAL := all
include scripts/kernel-paths.mk
include scripts/backends.mk

.PHONY: help backend-info check-backends
help:
	@echo 'gFlux: make [build|check|run|kmod] GFLUX_ARCH=x86|riscv GFLUX_BACKEND=linux|monitor [GFLUX_MM=kmod|umm]'
	@echo 'Backends: monitor (x86, no UINTR), linux (x86/RV64, kmod or UMM)'
	@echo 'Native output: build/<arch>-<backend>; override BUILD_DIR if needed.'
	@echo 'Run: make run ... RUN_ARGS="run --config BOOT_JSON"'
	@echo 'Guest run arguments use the existing GFLUX_* environment and gflux-manager CLI.'

backend-info:
	@echo 'GFLUX_ARCH=$(FLUX_ARCH) GFLUX_BACKEND=$(GFLUX_BACKEND)'
	@echo 'KERNEL_VERSION=$(KERNEL_VERSION)'
	@echo 'GFLUX_MM=$(GFLUX_MM)'
	@echo 'Linux source: $(GFLUX_LINUX_SOURCE)'
	@echo 'Linux port: gflux'
	@echo 'Backend implementation: $(GFLUX_PLATFORM)'
	@echo 'Build directory: $(BUILD_DIR)'
	@echo 'UPF_MM=$(UPF_MM)'

check-backends:
	python3 tests/unit/test-workspace.py
	python3 tests/unit/test-backends.py
	python3 tests/unit/test-kernel-port.py

ifeq ($(GFLUX_BACKEND),monitor)
include scripts/monitor.mk
check: check-backends
else
include scripts/linux.mk
endif
