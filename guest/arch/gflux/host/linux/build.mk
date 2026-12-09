# SPDX-License-Identifier: GPL-2.0
include $(GFLUX_ROOT)/scripts/linux-host.mk
# x86-64 ABI and compiler constraints for the userspace guest image.
UTS_MACHINE := x86_64
KBUILD_CFLAGS_MODULE += -fno-pic -fno-PIE -mcmodel=large
KBUILD_CFLAGS += -mno-sse -mno-mmx -mno-sse2 -mno-3dnow -mno-avx

# Public gflux ABI headers are shared with the runtime and host module.
KBUILD_CPPFLAGS += -I$(GFLUX_ROOT)/abi/include
KBUILD_CFLAGS += -fno-builtin

KBUILD_CFLAGS += -fPIC

NPROC=$(shell nproc)

GFLUX_INSTALL_JOB_FLAG = $(lastword $(filter -j% --jobs=%,$(MAKEFLAGS)))
GFLUX_INSTALL_JOBS = $(strip $(if $(GFLUX_INSTALL_JOB_FLAG),\
	$(if $(filter -j --jobs,$(GFLUX_INSTALL_JOB_FLAG)),$(NPROC),\
	$(patsubst --jobs=%,%,$(patsubst -j%,%,$(GFLUX_INSTALL_JOB_FLAG)))),\
	1))

LDFLAGS_vmlinux += -r
GFLUX_ENTRY_POINTS := $(shell cat $(srctree)/arch/gflux/host/linux/export.syms)

KBUILD_DEFCONFIG := linux_defconfig


all: gflux.o arch/gflux/include/generated/uapi/asm/syscall_defs.h

gflux.o: vmlinux
	$(OBJCOPY) $(if $(KEEP_EH_FRAMES),,-R .eh_frame) \
		$(GFLUX_OBJCOPY_ALIGN_FLAGS) \
		-R .syscall_defs $(foreach sym,$(GFLUX_ENTRY_POINTS),-G$(prefix)$(sym)) --prefix-symbols=$(prefix) \
		vmlinux gflux.o

arch/gflux/include/generated/uapi/asm/syscall_defs.h: vmlinux
	$(OBJCOPY) -j .syscall_defs -O binary --set-section-flags .syscall_defs=alloc $< $@
	$(Q) export tmpfile=$(shell mktemp); \
	sed 's/\x0//g' $@ > $$tmpfile; mv $$tmpfile $@ ; rm -f $$tmpfile

install: scripts_unifdef
	@mkdir -p $(INSTALL_PATH)/lib/
	@if [ ! -r $(INSTALL_PATH)/lib/gflux.o ] || ! cmp -s gflux.o $(INSTALL_PATH)/lib/gflux.o; then \
		echo "  INSTALL	$(INSTALL_PATH)/lib/gflux.o"; \
		cp gflux.o $(INSTALL_PATH)/lib/gflux.o; \
	fi
	@$(srctree)/arch/gflux/scripts/headers_install.py \
		-j$(GFLUX_INSTALL_JOBS) \
		$(INSTALL_PATH)/include

define archhelp
  echo '  install	- Install library and headers to INSTALL_PATH/{lib,include}'
endef
