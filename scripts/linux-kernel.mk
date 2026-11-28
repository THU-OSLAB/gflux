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
include scripts/flux-paths.mk
include scripts/linux-$(FLUX_ARCH).mk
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
include scripts/flux-config.mk

# Keep kernel .config as the merge base, but make each top-level build derive
# its exported FLUX_* knobs from the current invocation instead of reusing the
# previously merged values. Preserve the imported values only for menuconfig.
ifeq ($(filter menuconfig,$(MAKECMDGOALS)),)
$(eval $(call flux_reset_exported_config))
endif

OUTPUT := $(OBJ_DIR)/
export OUTPUT
KERNEL_MAKE := $(MAKE) -C $(srctree) O=$(KERNEL_OUT) ARCH=gflux $(KOPT)
BUILD_PATHS := $(sort $(BUILD_DIR) $(OUTPUT) $(EXEC_DIR) $(KERNEL_OUT))
CONFIG_STAMP := $(CONFIG_DIR)/.config.stamp
KERNEL_FLUX_O := $(KERNEL_OUT)/gflux.o
KERNEL_SYSCALL_DEFS := $(KERNEL_OUT)/arch/gflux/include/generated/uapi/asm/syscall_defs.h
INSTALL_STAMP := $(OUTPUT)include/kernel/.install.stamp

$(eval $(call flux_apply_build_config))
export $(addprefix CONFIG_GFLUX_,$(CONFIG_EXPORTS))
CONFIG_SIGNATURE := $(strip $(foreach name,$(CONFIG_EXPORTS),$(name)=$(strip $(CONFIG_GFLUX_$(name)));))


# fixdep watches these split-config markers rather than generated autoconf.h.
# Recreate them whenever the exported Flux configuration changes.
define flux_sync_config
tmp_autoconf=$$(mktemp); \
tmp_config=$$(mktemp); \
	changed=0; \
	{ \
	$(foreach name,$(CONFIG_EXPORTS),$(if $(strip $(CONFIG_GFLUX_$(name))),$(if $(call flux_autoconf_line,$(name)),printf '%s\n' '$(call flux_autoconf_line,$(name))';))) \
	} > $$tmp_autoconf; \
	{ \
	$(foreach name,$(CONFIG_EXPORTS),$(if $(strip $(CONFIG_GFLUX_$(name))),$(if $(call flux_kconfig_line,$(name)),printf '%s\n' '$(call flux_kconfig_line,$(name))';))) \
	$(if $(filter y,$(CONFIG_GFLUX_UPF_MM)),printf '%s\n' '# CONFIG_TRANSPARENT_HUGEPAGE is not set' '# CONFIG_HUGETLBFS is not set' '# CONFIG_COMPACTION is not set' '# CONFIG_MIGRATION is not set' '# CONFIG_USERFAULTFD is not set' '# CONFIG_SWAP is not set';) \
	} > $$tmp_config; \
mkdir -p $(dir $(AUTOCONF_H)); \
if ! cmp -s $$tmp_autoconf $(AUTOCONF_H) 2>/dev/null; then mv $$tmp_autoconf $(AUTOCONF_H); changed=1; else rm -f $$tmp_autoconf; fi; \
if ! cmp -s $$tmp_config $(FLUX_CONFIG) 2>/dev/null; then mv $$tmp_config $(FLUX_CONFIG); changed=1; else rm -f $$tmp_config; fi; \
if [ "$$changed" -eq 1 ] || [ ! -f $(CONFIG_STAMP) ] || [ "$$(cat $(CONFIG_STAMP) 2>/dev/null || true)" != '$(CONFIG_SIGNATURE)' ]; then \
	$(RM) $(KERNEL_OUT)/include/config/GFLUX_*; \
	printf '%s\n' '$(CONFIG_SIGNATURE)' > $(CONFIG_STAMP); \
fi
endef

RUST_TARGET := $(if $(filter riscv,$(FLUX_ARCH)),riscv64gc-unknown-linux-gnu,x86_64-unknown-linux-gnu)
RUST_SOURCES := $(shell find flux/arch flux/core flux/host abi/src -type f) flux/lib.rs flux/Cargo.toml abi/Cargo.toml Cargo.lock
TARGETS := $(EXEC_DIR)/gflux-backend-linux $(EXEC_DIR)/libgflux-linux.so

.PHONY: all kernel-library
all: $(TARGETS)

kernel-library: $(EXEC_DIR)/libgflux-linux.so

$(EXEC_DIR)/libgflux-linux.so: FORCE $(KERNEL_FLUX_O) scripts/linux-library.lds | $(EXEC_DIR)
	$(CC) -shared -Wl,-Bsymbolic -Wl,-z,noexecstack -Wl,-z,notext \
		-Wl,-T,scripts/linux-library.lds -Wl,--no-undefined -o $@ $(KERNEL_FLUX_O)

$(EXEC_DIR)/gflux-backend-linux: $(RUST_SOURCES) | $(EXEC_DIR)
	+CARGO_TARGET_RISCV64GC_UNKNOWN_LINUX_GNU_LINKER=$(CC) \
		cargo build --release -p gflux-backend-linux --target $(RUST_TARGET)
	install -m 0755 target/$(RUST_TARGET)/release/gflux-backend-linux $@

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

$(CONFIG_STAMP): FORCE scripts/flux-config.mk | $(OUTPUT)
	$(Q)$(call flux_sync_config)

# flux_sync_config updates both the stamp and the exported outer config files.
$(FLUX_CONFIG) $(AUTOCONF_H): $(CONFIG_STAMP)

$(DOT_CONFIG): $(CONFIG_STAMP) $(FLUX_CONFIG) | $(KERNEL_OUT)
	+$(call QUIET_CONF, $@)if [ ! -f $@ ]; then $(KERNEL_MAKE) $(KCONFIG); fi
	+$(Q)$(srctree)/scripts/kconfig/merge_config.sh -m -O $(KERNEL_OUT) $(DOT_CONFIG) $(FLUX_CONFIG)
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
	+$(Q)$(KERNEL_MAKE)

# Validate that the expected kernel outputs exist after kernel-check.
$(KERNEL_FLUX_O): $(DOT_CONFIG) $(ASM_CONFIG) | kernel-check
	@test -f $@

$(KERNEL_SYSCALL_DEFS): $(DOT_CONFIG) $(ASM_CONFIG) | kernel-check
	@test -f $@

# Install the exported kernel object and headers into the outer build tree.
$(OUTPUT)lib/flux.o $(INSTALL_STAMP) &: $(KERNEL_FLUX_O) $(KERNEL_SYSCALL_DEFS) | $(OUTPUT)
	$(Q)$(RM) -r $(OUTPUT)include/kernel
	+$(Q)$(KERNEL_MAKE) install INSTALL_PATH=$(OUTPUT)
	@touch $(INSTALL_STAMP)


clean:
	$(KERNEL_MAKE) clean
	$(RM) $(TARGETS)

mrproper: clean
	$(KERNEL_MAKE) mrproper

clean-conf:
	$(RM) $(AUTOCONF_H) $(FLUX_CONFIG)

FORCE:
.PHONY: all compile-commands clean mrproper clean-conf conf conf-kernel menuconfig FORCE kernel-check
.SECONDARY:
