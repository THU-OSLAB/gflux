# SPDX-License-Identifier: GPL-2.0
include $(GFLUX_ROOT)/scripts/flux-arch.mk
include $(GFLUX_ROOT)/scripts/flux-host.mk
ifneq ($(FLUX_HOST),linux)
$(error The Linux execution backend requires FLUX_HOST=linux)
endif
FLUX_ARCH_DIR := arch/gflux/arch/$(FLUX_ARCH)
include $(srctree)/$(FLUX_ARCH_DIR)/Makefile
# Kernel asm headers must precede UAPI headers with the same basename.
LINUXINCLUDE := -I$(srctree)/$(FLUX_ARCH_DIR)/include \
	-I$(srctree)/$(FLUX_ARCH_DIR)/include/uapi \
	-I$(srctree)/arch/gflux/backends/linux/include $(FLUX_NATIVE_INCLUDES) \
	$(subst -I$(srctree)/arch/gflux/include/uapi,\
		-I$(srctree)/arch/gflux/backends/linux/include/uapi \
		-I$(srctree)/arch/gflux/include/uapi,$(LINUXINCLUDE))

# Public Flux ABI headers are shared with the runtime and host module.
KBUILD_CPPFLAGS += -I$(GFLUX_ROOT)/include -I$(GFLUX_ROOT)/abi/include
KBUILD_CFLAGS += -fno-builtin

exec_format = $(firstword $(subst -, ,$(CONFIG_OUTPUT_FORMAT)))

ifneq (,$(filter elf64 elf32,$(exec_format)))
KBUILD_CFLAGS += -fPIC
else ifneq (,$(filter pe,$(exec_format)))
ifneq ($(CONFIG_OUTPUT_FORMAT),pe-x86-64)
prefix=_
KBUILD_CFLAGS += -fno-leading-underscore
endif
# Keep the arch-specific system headers reachable when building with O=.
LINUXINCLUDE := -isystem $(srctree)/arch/gflux/backends/linux/include/system $(LINUXINCLUDE)
# workaround for https://gcc.gnu.org/bugzilla/show_bug.cgi?id=52991
KBUILD_CFLAGS += -mno-ms-bitfields -D__DISABLE_EXPORTS
else ifneq (,$(CONFIG_OUTPUT_FORMAT))
$(error Unrecognized platform: $(CONFIG_OUTPUT_FORMAT))
endif

ifeq ($(shell uname -s), Linux)
NPROC=$(shell nproc)
else ifneq ($(shell uname -s | grep MSYS),)
NPROC=${NUMBER_OF_PROCESSORS}
else # e.g., FreeBSD
NPROC=$(shell sysctl -n hw.ncpu)
endif

FLUX_INSTALL_JOB_FLAG = $(lastword $(filter -j% --jobs=%,$(MAKEFLAGS)))
FLUX_INSTALL_JOBS = $(strip $(if $(FLUX_INSTALL_JOB_FLAG),\
	$(if $(filter -j --jobs,$(FLUX_INSTALL_JOB_FLAG)),$(NPROC),\
	$(patsubst --jobs=%,%,$(patsubst -j%,%,$(FLUX_INSTALL_JOB_FLAG)))),\
	1))

LDFLAGS_vmlinux += -r
FLUX_ENTRY_POINTS := $(shell cat $(srctree)/arch/gflux/backends/linux/export.syms)

KBUILD_DEFCONFIG := $(if $(filter riscv,$(FLUX_ARCH)),riscv_defconfig,x86_host_defconfig)

core-y += arch/gflux/kernel/
core-y += arch/gflux/backends/linux/kernel/
core-y += arch/gflux/backends/linux/host/$(FLUX_HOST)/
core-y += $(FLUX_ARCH_DIR)/kernel/
core-y += arch/gflux/backends/linux/mm/
core-y += arch/gflux/backends/linux/drivers/

all: gflux.o arch/gflux/include/generated/uapi/asm/syscall_defs.h

gflux.o: vmlinux $(if $(filter riscv,$(FLUX_ARCH)),$(srctree)/arch/gflux/backends/linux/scripts/check_integer_abi.py)
	$(if $(filter riscv,$(FLUX_ARCH)),$(Q)$(PYTHON3) $(srctree)/arch/gflux/backends/linux/scripts/check_integer_abi.py $(objtree))
	$(OBJCOPY) $(if $(KEEP_EH_FRAMES),,-R .eh_frame) \
		$(FLUX_OBJCOPY_ALIGN_FLAGS) \
		-R .syscall_defs $(foreach sym,$(FLUX_ENTRY_POINTS),-G$(prefix)$(sym)) --prefix-symbols=$(prefix) \
		vmlinux gflux.o

arch/gflux/include/generated/uapi/asm/syscall_defs.h: vmlinux
	$(OBJCOPY) -j .syscall_defs -O binary --set-section-flags .syscall_defs=alloc $< $@
	$(Q) export tmpfile=$(shell mktemp); \
	sed 's/\x0//g' $@ > $$tmpfile; mv $$tmpfile $@ ; rm -f $$tmpfile

# Syscall table generation
archheaders:
	$(Q)$(MAKE) $(build)=$(FLUX_ARCH_DIR)/kernel/syscalls all

install: scripts_unifdef
	@mkdir -p $(INSTALL_PATH)/lib/
	@if [ ! -r $(INSTALL_PATH)/lib/flux.o ] || ! cmp -s gflux.o $(INSTALL_PATH)/lib/flux.o; then \
		echo "  INSTALL	$(INSTALL_PATH)/lib/flux.o"; \
		cp gflux.o $(INSTALL_PATH)/lib/flux.o; \
	fi
	@$(srctree)/arch/gflux/backends/linux/scripts/headers_install.py \
		-j$(FLUX_INSTALL_JOBS) \
		$(INSTALL_PATH)/include

define archhelp
  echo '  install	- Install library and headers to INSTALL_PATH/{lib,include}'
endef
