# Shadow CPL2 builds share one guest ABI. Detach also changes the guest
# entry convention and the Linux host image loader.
ifneq ($(filter-out 0 1 pks y Y yes YES true TRUE n N no NO false FALSE,$(RING2)),)
$(error RING2 must be 0, 1 or pks)
endif
RING2 ?= $(if $(filter ring2_defconfig,$(KCONFIG)),1,0)
GFLUX_MM ?= shadow
ifeq ($(GFLUX_MM),detach)
ifneq ($(RING2),pks)
$(error GFLUX_MM=detach requires RING2=pks)
endif
else ifneq ($(GFLUX_MM),shadow)
$(error GFLUX_MM must be shadow or detach)
endif
export RING2 GFLUX_MM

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
