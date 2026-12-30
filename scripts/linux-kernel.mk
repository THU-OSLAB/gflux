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

OBJ_DIR := $(BUILD_DIR)/obj
EXEC_DIR := $(BUILD_DIR)
KERNEL_OUT := $(BUILD_DIR)/kernel
GFLUX_CONFIG := $(OBJ_DIR)/.config

include scripts/gflux-config.mk

OUTPUT := $(OBJ_DIR)/
export OUTPUT
KERNEL_MAKE := $(MAKE) -C $(srctree) O=$(KERNEL_OUT) ARCH=gflux
BUILD_PATHS := $(sort $(BUILD_DIR) $(OUTPUT) $(EXEC_DIR) $(KERNEL_OUT))
DOT_CONFIG := $(KERNEL_OUT)/.config
OBJECT_CONFIG := $(KERNEL_OUT)/.gflux-object-config

RUST_TARGET := x86_64-unknown-linux-gnu
TARGETS := $(EXEC_DIR)/gflux-host-linux $(EXEC_DIR)/gflux-guest.elf

all: $(TARGETS)

kernel-image: $(EXEC_DIR)/gflux-guest.elf

# Replacing .config can leave stale split-config markers for options
# that disappeared. C and assembly must agree on the task layout.
$(EXEC_DIR)/gflux-guest.elf: $(DOT_CONFIG) FORCE | $(EXEC_DIR)
	+$(Q)if ! cmp -s $(DOT_CONFIG) $(OBJECT_CONFIG); then \
		$(KERNEL_MAKE) clean && cp $(DOT_CONFIG) $(OBJECT_CONFIG); \
	fi
	+$(Q)$(KERNEL_MAKE) vmlinux
	$(Q)cmp -s $(KERNEL_OUT)/vmlinux $@ || install -m 0644 $(KERNEL_OUT)/vmlinux $@

$(EXEC_DIR)/gflux-host-linux: FORCE | $(EXEC_DIR)
	+cargo build --release -p gflux-host-linux --target $(RUST_TARGET)
	$(Q)cmp -s target/$(RUST_TARGET)/release/gflux-host-linux $@ || \
		install -m 0755 target/$(RUST_TARGET)/release/gflux-host-linux $@

compile-commands:
	python3 scripts/gen_compile_commands.py --build-dir "$(BUILD_DIR)" --output "$(BUILD_DIR)/compile_commands.json"

$(BUILD_PATHS):
	$(Q)mkdir -p $@

# Kconfig owns generated headers. Only override CPU settings when explicitly
# requested via SMP or MAX_CPUS.
$(GFLUX_CONFIG): FORCE | $(OUTPUT)
	$(Q)set -e; { :; \
	$(foreach name,$(CONFIG_EXPORTS),$(if $(call gflux_kconfig_line,$(name)),printf '%s\n' '$(call gflux_kconfig_line,$(name))';)) \
	} > $@.tmp; \
	if cmp -s $@.tmp $@; then rm -f $@.tmp; else mv $@.tmp $@; fi

$(DOT_CONFIG): $(GFLUX_CONFIG) | $(KERNEL_OUT)
	+$(call QUIET_CONF, $@)if [ ! -f $@ ]; then $(KERNEL_MAKE) $(KCONFIG); fi
	+$(Q)if [ -s $(GFLUX_CONFIG) ]; then \
		$(srctree)/scripts/kconfig/merge_config.sh -m -O $(KERNEL_OUT) $(DOT_CONFIG) $(GFLUX_CONFIG); \
	fi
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
.PHONY: all kernel-image compile-commands clean mrproper clean-conf conf conf-kernel menuconfig FORCE
.SECONDARY:
