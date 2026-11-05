# Only Linux builds need the source lock. Running an existing binary, building
# a host module against its own KDIR, and building libc do not mutate Linux.
.PHONY: run kmod build-glibc
run:
	$(BUILD_DIR)/gflux-backend-linux $(RUN_ARGS)

kmod:
	$(MAKE) -C kmod FLUX_ARCH=$(FLUX_ARCH)

build-glibc:
	./scripts/$(if $(filter riscv,$(FLUX_ARCH)),build-riscv-glibc.sh,build-glibc.sh)

# Keep the whole Linux/runtime build inside one patch transaction, including
# failed builds and multiple goals. The lock is shared with guest builds.
ifeq ($(FLUX_PATCH_TRANSACTION),1)
include scripts/flux-host.mk
include scripts/linux-kernel.mk

.PHONY: build check
build: all

check:
	python3 tests/unit/test-backends.py
	$(MAKE) conf-kernel

else
native_goals := $(filter-out help backend-info check-backends run kmod build-glibc,$(if $(MAKECMDGOALS),$(MAKECMDGOALS),all))
native_first := $(firstword $(native_goals))
.PHONY: $(native_goals)
ifneq ($(native_first),)
$(native_first):
	+./scripts/flux-kernel-patches.sh run -- python3 scripts/native-build.py \
		--build-dir "$(BUILD_DIR)" -- $(MAKE) FLUX_PATCH_TRANSACTION=1 \
		UPF_MM=$(UPF_MM) $(if $(MPK),MPK=$(MPK)) $(native_goals)
$(filter-out $(native_first),$(native_goals)): $(native_first)
	@:
endif
endif
