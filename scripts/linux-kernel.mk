# Do not use make's built-in rules
# (this improves performance and avoids hard-to-debug behaviour);
# also do not print "Entering directory..." messages from make
.SUFFIXES:
MAKEFLAGS += -r --no-print-directory

KERNEL_DIR := $(GFLUX_LINUX_SOURCE)

ifneq ($(silent),1)
  ifneq ($(V),1)
	QUIET_CONF           = @echo '  CONF    '$@;
	Q = @
  endif
endif

ifeq (,$(srctree))
  srctree := $(KERNEL_DIR)
endif
export srctree

include $(srctree)/tools/scripts/Makefile.include
OBJ_DIR := $(BUILD_DIR)/obj
EXEC_DIR := $(BUILD_DIR)
KERNEL_OUT := $(BUILD_DIR)/kernel
GFLUX_CONFIG := $(OBJ_DIR)/.config
NO_CONFIG_GOALS := clean mrproper clean-conf compile-commands

# Reuse an existing kernel .config as the base so top-level builds pick up
# menuconfig changes instead of regenerating from defconfig every time.
# Skip cleanup and compilation-database-only invocations; neither should
# regenerate the current build configuration.
ifeq ($(strip $(MAKECMDGOALS)),)
-include $(KERNEL_OUT)/.config
else ifneq ($(filter-out $(NO_CONFIG_GOALS),$(MAKECMDGOALS)),)
-include $(KERNEL_OUT)/.config
endif
include scripts/gflux-config.mk

# Keep kernel .config as the merge base, but make each top-level build derive
# its exported configuration from the current invocation instead of reusing the
# previously merged values. Preserve the imported values only for menuconfig.
ifeq ($(filter menuconfig,$(MAKECMDGOALS)),)
$(eval $(call gflux_reset_exported_config))
endif

OUTPUT := $(OBJ_DIR)/
export OUTPUT
KERNEL_MAKE := $(MAKE) -C $(srctree) O=$(KERNEL_OUT) ARCH=gflux
BUILD_PATHS := $(sort $(BUILD_DIR) $(OUTPUT) $(EXEC_DIR) $(KERNEL_OUT))
DOT_CONFIG := $(KERNEL_OUT)/.config
OBJECT_CONFIG := $(KERNEL_OUT)/.gflux-object-config

$(eval $(call gflux_apply_build_config))
export $(addprefix CONFIG_,$(CONFIG_EXPORTS))

RUST_TARGET := x86_64-unknown-linux-gnu
RUST_SOURCES := $(shell find host/src abi/src abi/include -type f) host/Cargo.toml abi/Cargo.toml Cargo.lock
TARGETS := $(EXEC_DIR)/gflux-host-linux $(EXEC_DIR)/gflux-guest.elf

.PHONY: all kernel-image
all: $(TARGETS)

kernel-image: $(EXEC_DIR)/gflux-guest.elf

# Replacing .config can leave stale split-config markers for options
# that disappeared. C and assembly must agree on the task layout.
$(EXEC_DIR)/gflux-guest.elf: $(DOT_CONFIG) FORCE | $(EXEC_DIR)
	+$(Q)if ! cmp -s $(DOT_CONFIG) $(OBJECT_CONFIG); then \
		$(KERNEL_MAKE) clean && cp $(DOT_CONFIG) $(OBJECT_CONFIG); \
	fi
	+$(Q)$(KERNEL_MAKE) vmlinux
	$(Q)install -m 0644 $(KERNEL_OUT)/vmlinux $@

$(EXEC_DIR)/gflux-host-linux: $(RUST_SOURCES) | $(EXEC_DIR)
	+cargo build --release -p gflux-host-linux --target $(RUST_TARGET)
	install -m 0755 target/$(RUST_TARGET)/release/gflux-host-linux $@

all compile-commands:
	python3 scripts/gen_compile_commands.py --build-dir "$(BUILD_DIR)" --output "$(BUILD_DIR)/compile_commands.json"

$(BUILD_PATHS):
	$(Q)mkdir -p $@

# Kconfig owns generated headers. Only pass the requested CPU settings.
$(GFLUX_CONFIG): FORCE scripts/gflux-config.mk | $(OUTPUT)
	$(Q)set -e; { \
	$(foreach name,$(CONFIG_EXPORTS),$(if $(call gflux_kconfig_line,$(name)),printf '%s\n' '$(call gflux_kconfig_line,$(name))';)) \
	} > $@.tmp; \
	if cmp -s $@.tmp $@; then rm -f $@.tmp; else mv $@.tmp $@; fi

$(DOT_CONFIG): $(GFLUX_CONFIG) | $(KERNEL_OUT)
	+$(call QUIET_CONF, $@)if [ ! -f $@ ]; then $(KERNEL_MAKE) $(KCONFIG); fi
	+$(Q)$(srctree)/scripts/kconfig/merge_config.sh -m -O $(KERNEL_OUT) $(DOT_CONFIG) $(GFLUX_CONFIG)
	+$(Q)$(KERNEL_MAKE) olddefconfig
	+$(Q)$(KERNEL_MAKE) syncconfig

conf: $(GFLUX_CONFIG)

conf-kernel: $(DOT_CONFIG)

menuconfig: $(DOT_CONFIG) | $(KERNEL_OUT)
	+$(Q)$(KERNEL_MAKE) menuconfig

clean:
	$(KERNEL_MAKE) clean
	$(RM) $(TARGETS)

mrproper: clean
	$(KERNEL_MAKE) mrproper

clean-conf:
	$(RM) $(GFLUX_CONFIG)

FORCE:
.PHONY: all compile-commands clean mrproper clean-conf conf conf-kernel menuconfig FORCE
.SECONDARY:
