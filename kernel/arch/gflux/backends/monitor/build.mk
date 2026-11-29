# SPDX-License-Identifier: GPL-2.0

KBUILD_CFLAGS += -fno-builtin
# This is a statically linked kernel, not an interposable shared library.
# Keep PIC for the image/per-CPU layout, but allow same-unit function folding
# and inlining. Explicit weak definitions (including per-CPU symbols) retain
# their normal link-time semantics. Modules keep their existing flags.
KBUILD_CFLAGS_KERNEL += $(call cc-option,-fno-semantic-interposition)
# The image is outside the signed-32-bit range; do not relax GOT loads into
# absolute 32-bit immediates. Per-CPU symbols remain zero-based offsets.
KBUILD_LDFLAGS += --no-relax

# gFlux uses the x86-64 ABI even though the build ARCH is "gflux".  Expose the
# hardware ABI through uname(2) so userspace feature probes do not treat gFlux as
# an unknown/compat architecture.
UTS_MACHINE := x86_64

# The in-kernel x86-64 module loader handles the standard non-PIC relocation
# set.  Do not leak the embedded kernel's -fPIC requirement into modules.
KBUILD_CFLAGS_MODULE += -fno-pic -fno-PIE -mcmodel=large

# Image addresses and zero-based per-CPU offsets are more than 2 GiB apart.
# Large PIC keeps even file-local per-CPU address materialization correct;
# hand-written hot entry accesses use direct GS offsets below 2 GiB.
ifeq ($(CONFIG_GFLUX_COMPACT_CODE),y)
KBUILD_CFLAGS += -fPIC -mcmodel=small
else
KBUILD_CFLAGS += -fPIC -mcmodel=large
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


core-y += arch/gflux/kernel/
core-y += arch/gflux/mm/
core-y += arch/gflux/backends/monitor/kernel/
core-y += arch/gflux/backends/monitor/mm/
core-y += arch/gflux/drivers/
core-y += arch/gflux/lib/
core-y += arch/gflux/crypto/

all: gflux.elf

quiet_cmd_gflux_elf = OBJCOPY $@
      cmd_gflux_elf = $(OBJCOPY) --strip-debug $< $@

gflux.elf: vmlinux FORCE
	# vmlinux is PHONY: if_changed filters it out of newer-prereqs.
	# Always refresh from the image that just finished linking.
	$(call cmd,gflux_elf)

targets += gflux.elf

# Syscall table generation
archheaders:
	$(Q)$(MAKE) $(build)=arch/gflux/kernel/syscalls all

install: gflux.elf scripts_unifdef
	@mkdir -p $(INSTALL_PATH)/boot/
	$(Q)install -m 0644 gflux.elf $(INSTALL_PATH)/boot/gflux.elf
	@$(srctree)/arch/gflux/scripts/headers_install.py \
		-j$(GFLUX_INSTALL_JOBS) \
		$(INSTALL_PATH)/include

define archhelp
  echo '  install	- Install native ELF and headers to INSTALL_PATH/{boot,include}'
endef
