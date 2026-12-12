# RING2=1 and RING2=pks use the same CPL2 guest and host process ABI.
# Only the external module selects the supervisor protection mechanism.
ifneq ($(filter-out 0 1 pks y Y yes YES true TRUE n N no NO false FALSE,$(RING2)),)
$(error RING2 must be 0, 1 or pks)
endif
RING2 ?= $(if $(filter ring2_defconfig,$(KCONFIG)),1,0)
export RING2

# Only host Linux builds mutate the guest tree. Running an existing binary
# and building a host module against its own KDIR do not.
.PHONY: run kmod
run:
	$(BUILD_DIR)/gflux-host-linux $(RUN_ARGS)

kmod:
	$(MAKE) -C host/linux/kmod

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
