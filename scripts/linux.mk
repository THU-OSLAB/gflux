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
	$(MAKE) conf-kernel

else
delegated_goals := $(filter-out help info run kmod build-glibc,$(if $(MAKECMDGOALS),$(MAKECMDGOALS),all))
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
