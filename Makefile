.DEFAULT_GOAL := all
include scripts/kernel-paths.mk
BUILD_DIR ?= $(if $(OUTPUT),$(OUTPUT),$(GFLUX_ROOT)/build/linux)
override BUILD_DIR := $(abspath $(BUILD_DIR))
export BUILD_DIR
KCONFIG ?= defconfig

.PHONY: help info
help:
	@echo 'gflux: make [build|check|run|kmod|compile-commands]'
	@echo 'Build output: $(BUILD_DIR); override BUILD_DIR if needed.'
	@echo 'Run: make run ... RUN_ARGS="run --config BOOT_JSON"'

info:
	@echo 'Build directory: $(BUILD_DIR)'
	@echo 'Linux source: $(GFLUX_LINUX_SOURCE)'

# Only guest builds mutate the guest tree. Running an existing binary
# and building a host module against its own KDIR do not.
.PHONY: run kmod
run:
	$(BUILD_DIR)/gflux-host-linux $(RUN_ARGS)

kmod:
	$(MAKE) -C host/kmod

# Keep the whole Linux build inside one patch transaction, including failed
# builds and multiple goals.
ifeq ($(GFLUX_PATCH_TRANSACTION),1)
include scripts/linux-kernel.mk

.PHONY: build check
build: all

check:
	$(MAKE) conf-kernel

else
delegated_goals := $(filter-out help info run kmod,$(if $(MAKECMDGOALS),$(MAKECMDGOALS),all))
first_goal := $(firstword $(delegated_goals))
.PHONY: $(delegated_goals)
ifneq ($(first_goal),)
$(first_goal):
	+./scripts/gflux-kernel-patches.sh run -- $(MAKE) GFLUX_PATCH_TRANSACTION=1 \
		$(delegated_goals)
$(filter-out $(first_goal),$(delegated_goals)): $(first_goal)
	@:
endif
endif
