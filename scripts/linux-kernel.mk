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

PREFIX := /usr
BINDIR := $(PREFIX)/bin
INCDIR := $(PREFIX)/include
LIBDIR := $(PREFIX)/lib

ifeq (,$(srctree))
  srctree := $(KERNEL_DIR)
endif
export srctree

include $(srctree)/tools/scripts/Makefile.include
include scripts/gflux-paths.mk
include scripts/linux-x86.mk
include scripts/linux-host.mk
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
KERNEL_MAKE := $(MAKE) -C $(srctree) O=$(KERNEL_OUT) ARCH=gflux $(KOPT)
BUILD_PATHS := $(sort $(BUILD_DIR) $(OUTPUT) $(EXEC_DIR) $(KERNEL_OUT))
CONFIG_STAMP := $(CONFIG_DIR)/.config.stamp
KERNEL_GFLUX_O := $(KERNEL_OUT)/gflux.o
KERNEL_SYSCALL_DEFS := $(KERNEL_OUT)/arch/gflux/include/generated/uapi/asm/syscall_defs.h
INSTALL_STAMP := $(OUTPUT)include/kernel/.install.stamp

$(eval $(call gflux_apply_build_config))
export $(addprefix CONFIG_,$(CONFIG_EXPORTS))
CONFIG_SIGNATURE := $(strip $(foreach name,$(CONFIG_EXPORTS),$(name)=$(strip $(CONFIG_$(name)));))


# fixdep watches these split-config markers rather than generated autoconf.h.
# Recreate them whenever the exported gflux configuration changes.
define gflux_sync_config
tmp_autoconf=$$(mktemp); \
tmp_config=$$(mktemp); \
	changed=0; \
	{ \
	$(foreach name,$(CONFIG_EXPORTS),$(if $(strip $(CONFIG_$(name))),$(if $(call gflux_autoconf_line,$(name)),printf '%s\n' '$(call gflux_autoconf_line,$(name))';))) \
	} > $$tmp_autoconf; \
	{ \
	$(foreach name,$(CONFIG_EXPORTS),$(if $(strip $(CONFIG_$(name))),$(if $(call gflux_kconfig_line,$(name)),printf '%s\n' '$(call gflux_kconfig_line,$(name))';))) \
	} > $$tmp_config; \
mkdir -p $(dir $(AUTOCONF_H)); \
if ! cmp -s $$tmp_autoconf $(AUTOCONF_H) 2>/dev/null; then mv $$tmp_autoconf $(AUTOCONF_H); changed=1; else rm -f $$tmp_autoconf; fi; \
if ! cmp -s $$tmp_config $(GFLUX_CONFIG) 2>/dev/null; then mv $$tmp_config $(GFLUX_CONFIG); changed=1; else rm -f $$tmp_config; fi; \
if [ "$$changed" -eq 1 ] || [ ! -f $(CONFIG_STAMP) ] || [ "$$(cat $(CONFIG_STAMP) 2>/dev/null || true)" != '$(CONFIG_SIGNATURE)' ]; then \
	$(RM) $(KERNEL_OUT)/include/config/GFLUX_* $(KERNEL_OUT)/include/config/RING2; \
	printf '%s\n' '$(CONFIG_SIGNATURE)' > $(CONFIG_STAMP); \
fi
endef

RUST_TARGET := x86_64-unknown-linux-gnu
RUST_SOURCES := $(shell find host/linux/src abi/src abi/include -type f) host/linux/Cargo.toml abi/Cargo.toml abi/build.rs Cargo.lock
TARGETS := $(EXEC_DIR)/gflux-host-linux $(EXEC_DIR)/libgflux-linux.so

# kallsyms must describe the final shared object: the relocatable vmlinux has a
# different section layout. Link the shared object, derive its symbol map,
# rebuild the guest kernel with that map, and repeat until the layout stops
# moving (the kernel's kallsyms link passes do the same for the final image).
# That link allows three passes; keep the same bound so a layout that keeps
# moving fails the build instead of looping.
KALLSYMS_SYSMAP := $(EXEC_DIR)/libgflux-linux.so.sysmap
KALLSYMS_PASSES := 3
KALLSYMS_IMAGE_LINK = $(CC) -shared -Wl,-Bsymbolic -Wl,-z,noexecstack -Wl,-z,notext \
	-Wl,-T,scripts/linux-library.lds \
	-Wl,--no-undefined -o $@ $(KERNEL_GFLUX_O)

.PHONY: all kernel-library
all: $(TARGETS)

kernel-library: $(EXEC_DIR)/libgflux-linux.so

$(EXEC_DIR)/libgflux-linux.so: FORCE $(KERNEL_GFLUX_O) scripts/linux-library.lds | $(EXEC_DIR)
	+$(Q)set -e; \
	sysmap=$(abspath $(KALLSYMS_SYSMAP)); \
	$(KALLSYMS_IMAGE_LINK); \
	nm -n $@ | sed -f $(srctree)/scripts/mksysmap > $$sysmap.next; \
	pass=0; \
	while ! cmp -s $$sysmap $$sysmap.next; do \
		if [ $$pass -ge $(KALLSYMS_PASSES) ]; then \
			echo 'kallsyms: final image layout did not converge' >&2; \
			exit 1; \
		fi; \
		pass=$$((pass + 1)); \
		mv $$sysmap.next $$sysmap; \
		touch $(KERNEL_OUT)/vmlinux.o; \
		$(KERNEL_MAKE) GFLUX_KALLSYMS_SYSMAP=$$sysmap all; \
		$(KALLSYMS_IMAGE_LINK); \
		nm -n $@ | sed -f $(srctree)/scripts/mksysmap > $$sysmap.next; \
	done; \
	rm -f $$sysmap.next

# The host crate compiles its ring2 paths only when the guest does; the stamp
# makes a feature change rebuild the binary make would otherwise reuse.
GFLUX_HOST_FEATURES := $(if $(filter y,$(CONFIG_GFLUX_DETACH)),--features detach,$(if $(filter y,$(CONFIG_RING2)),--features ring2,))
HOST_FEATURES_STAMP := $(BUILD_DIR)/.host-features

$(HOST_FEATURES_STAMP): FORCE | $(BUILD_DIR)
	@printf '%s\n' '$(GFLUX_HOST_FEATURES)' | cmp -s - $@ || \
		printf '%s\n' '$(GFLUX_HOST_FEATURES)' > $@

$(EXEC_DIR)/gflux-host-linux: $(RUST_SOURCES) $(HOST_FEATURES_STAMP) | $(EXEC_DIR)
	+cargo build --release -p gflux-host-linux --target $(RUST_TARGET) $(GFLUX_HOST_FEATURES)
	install -m 0755 target/$(RUST_TARGET)/release/gflux-host-linux $@

all compile-commands:
	python3 scripts/gen_compile_commands.py --build-dir "$(BUILD_DIR)" --output "$(BUILD_DIR)/compile_commands.json"

ASM_UAPI_GENERATED:=$(KERNEL_OUT)/arch/gflux/include/generated/uapi/asm
ASM_CONFIG:=$(ASM_UAPI_GENERATED)/config.h
DOT_CONFIG:=$(KERNEL_OUT)/.config

$(BUILD_PATHS):
	$(Q)mkdir -p $@

$(ASM_CONFIG):
	$(Q)mkdir -p $$(dirname $@)
	$(Q)echo "" > $@

$(CONFIG_STAMP): FORCE scripts/gflux-config.mk | $(OUTPUT)
	$(Q)$(call gflux_sync_config)

# gflux_sync_config updates both the stamp and the exported outer config files.
$(GFLUX_CONFIG) $(AUTOCONF_H): $(CONFIG_STAMP)

$(DOT_CONFIG): $(CONFIG_STAMP) $(GFLUX_CONFIG) | $(KERNEL_OUT)
	+$(call QUIET_CONF, $@)if [ ! -f $@ ]; then $(KERNEL_MAKE) $(KCONFIG); fi
	+$(Q)$(srctree)/scripts/kconfig/merge_config.sh -m -O $(KERNEL_OUT) $(DOT_CONFIG) $(GFLUX_CONFIG)
	+$(Q)$(KERNEL_MAKE) olddefconfig
	+$(Q)$(KERNEL_MAKE) syncconfig

conf: $(CONFIG_STAMP)

conf-kernel: $(CONFIG_STAMP) $(DOT_CONFIG) $(ASM_CONFIG)

menuconfig: $(CONFIG_STAMP) $(DOT_CONFIG) | $(KERNEL_OUT)
	+$(Q)$(KERNEL_MAKE) menuconfig

.PHONY: kernel-check

# Always let the kernel build system check whether sources changed; it will
# no-op on its own when nothing in the kernel tree or .config changed.
kernel-check: $(DOT_CONFIG) $(ASM_CONFIG) | $(KERNEL_OUT)
	+$(Q)if [ -f $(KALLSYMS_SYSMAP) ]; then \
		$(KERNEL_MAKE) GFLUX_KALLSYMS_SYSMAP=$(abspath $(KALLSYMS_SYSMAP)); \
	else \
		$(KERNEL_MAKE); \
	fi

# Validate that the expected kernel outputs exist after kernel-check.
$(KERNEL_GFLUX_O): $(DOT_CONFIG) $(ASM_CONFIG) | kernel-check
	@test -f $@

$(KERNEL_SYSCALL_DEFS): $(DOT_CONFIG) $(ASM_CONFIG) | kernel-check
	@test -f $@

# Install the exported kernel object and headers into the outer build tree.
$(OUTPUT)lib/gflux.o $(INSTALL_STAMP) &: $(KERNEL_GFLUX_O) $(KERNEL_SYSCALL_DEFS) | $(OUTPUT)
	$(Q)$(RM) -r $(OUTPUT)include/kernel
	+$(Q)$(KERNEL_MAKE) install INSTALL_PATH=$(OUTPUT)
	@touch $(INSTALL_STAMP)


clean:
	$(KERNEL_MAKE) clean
	$(RM) $(TARGETS) $(KALLSYMS_SYSMAP) $(KALLSYMS_SYSMAP).next

mrproper: clean
	$(KERNEL_MAKE) mrproper

clean-conf:
	$(RM) $(AUTOCONF_H) $(GFLUX_CONFIG)

FORCE:
.PHONY: all compile-commands clean mrproper clean-conf conf conf-kernel menuconfig FORCE kernel-check
.SECONDARY:
