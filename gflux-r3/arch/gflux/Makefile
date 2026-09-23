# SPDX-License-Identifier: GPL-2.0

# Public gFlux ABI headers are shared with the runtime and host module.
KBUILD_CPPFLAGS += -I$(srctree)/host-abi/include
KBUILD_CFLAGS += -fno-builtin
# The image is outside the signed-32-bit range; do not relax GOT loads into
# absolute 32-bit immediates. Per-CPU symbols remain zero-based offsets.
KBUILD_LDFLAGS += --no-relax

# gFlux uses the x86-64 ABI even though the build ARCH is "gflux".  Expose the
# hardware ABI through uname(2) so userspace feature probes do not treat gFlux as
# an unknown/compat architecture.
UTS_MACHINE := x86_64

exec_format = $(firstword $(subst -, ,$(CONFIG_OUTPUT_FORMAT)))

# The in-kernel x86-64 module loader handles the standard non-PIC relocation
# set.  Do not leak the embedded kernel's -fPIC requirement into modules.
KBUILD_CFLAGS_MODULE += -fno-pic -fno-PIE -mcmodel=large

ifneq (,$(filter elf64 elf32,$(exec_format)))
# Image addresses and zero-based per-CPU offsets are more than 2 GiB apart.
# Large PIC keeps even file-local per-CPU address materialization correct;
# hand-written hot entry accesses use direct GS offsets below 2 GiB.
KBUILD_CFLAGS += -fPIC -mcmodel=large
else ifneq (,$(filter pe,$(exec_format)))
ifneq ($(CONFIG_OUTPUT_FORMAT),pe-x86-64)
prefix=_
KBUILD_CFLAGS += -fno-leading-underscore
endif
# Keep the arch-specific system headers reachable when building with O=.
LINUXINCLUDE := -isystem $(srctree)/arch/gflux/include/system $(LINUXINCLUDE)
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

GFLUX_INSTALL_JOB_FLAG = $(lastword $(filter -j% --jobs=%,$(MAKEFLAGS)))
GFLUX_INSTALL_JOBS = $(strip $(if $(GFLUX_INSTALL_JOB_FLAG),\
	$(if $(filter -j --jobs,$(GFLUX_INSTALL_JOB_FLAG)),$(NPROC),\
	$(patsubst --jobs=%,%,$(patsubst -j%,%,$(GFLUX_INSTALL_JOB_FLAG)))),\
	1))

#
# Prevent GCC from generating any FP code by mistake.
#
# This must happen before we try the -mpreferred-stack-boundary, see:
#
#    https://gcc.gnu.org/bugzilla/show_bug.cgi?id=53383
#
KBUILD_CFLAGS += -mno-sse -mno-mmx -mno-sse2 -mno-3dnow -mno-avx

GFLUX_ENTRY_POINTS := $(shell cat $(srctree)/arch/gflux/export.syms)

core-y += arch/gflux/kernel/
core-y += arch/gflux/mm/
core-y += arch/gflux/drivers/
core-$(CONFIG_GFLUX_SELFTEST) += arch/gflux/test-build/

all: gflux.o arch/gflux/include/generated/uapi/asm/syscall_defs.h

gflux.o: vmlinux
	$(OBJCOPY) $(if $(KEEP_EH_FRAMES),,-R .eh_frame) \
		-R .syscall_defs $(foreach sym,$(GFLUX_ENTRY_POINTS),-G$(prefix)$(sym)) --prefix-symbols=$(prefix) \
		vmlinux gflux.o

arch/gflux/include/generated/uapi/asm/syscall_defs.h: vmlinux
	$(OBJCOPY) -j .syscall_defs -O binary --set-section-flags .syscall_defs=alloc $< $@
	$(Q) export tmpfile=$(shell mktemp); \
	sed 's/\x0//g' $@ > $$tmpfile; mv $$tmpfile $@ ; rm -f $$tmpfile

# Syscall table generation
archheaders:
	$(Q)$(MAKE) $(build)=arch/gflux/kernel/x86/syscalls all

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
