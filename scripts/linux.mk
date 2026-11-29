# Only host Linux builds mutate the guest tree. Running an existing binary,
# building a host module against its own KDIR, and building libc do not.
.PHONY: run kmod build-glibc
run:
	$(BUILD_DIR)/gflux-host-linux $(RUN_ARGS)

kmod:
	$(MAKE) -C host/linux/kmod

build-glibc:
	./scripts/build-glibc.sh

# Keep the whole Linux build inside one patch transaction, including failed
# builds and multiple goals.
ifeq ($(GFLUX_PATCH_TRANSACTION),1)
include scripts/linux-kernel.mk

.PHONY: build check
build: all

check:
	python3 tests/unit/test-kernel-port.py
	$(MAKE) conf-kernel

else
native_goals := $(filter-out help info check-workspace run kmod build-glibc,$(if $(MAKECMDGOALS),$(MAKECMDGOALS),all))
native_first := $(firstword $(native_goals))
.PHONY: $(native_goals)
ifneq ($(native_first),)
$(native_first):
	+./scripts/flux-kernel-patches.sh run -- $(MAKE) GFLUX_PATCH_TRANSACTION=1 \
		$(if $(MPK),MPK=$(MPK)) $(native_goals)
$(filter-out $(native_first),$(native_goals)): $(native_first)
	@:
endif
endif
