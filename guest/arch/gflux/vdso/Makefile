# SPDX-License-Identifier: GPL-2.0

obj-y += image.o blob.o
targets += vclock_gettime.o gate.o vdso.so

# The vDSO is application code: position independent and uninstrumented.
GCOV_PROFILE_vclock_gettime.o := n
KCOV_INSTRUMENT_vclock_gettime.o := n
UBSAN_SANITIZE_vclock_gettime.o := n
CFLAGS_vclock_gettime.o += -fPIC -fno-stack-protector -fno-asynchronous-unwind-tables -mno-red-zone
CFLAGS_vclock_gettime.o += -DDISABLE_BRANCH_PROFILING -DBUILD_VDSO -I$(srctree)
CFLAGS_REMOVE_vclock_gettime.o = $(CC_FLAGS_FTRACE)

# Linux x86 exports the ABI and uses lib/vdso/gettimeofday.c. gflux supplies
# the clocksource and the syscall fallback.
$(obj)/vclock_gettime.o: $(GFLUX_VDSO_CLOCK_SOURCE) FORCE
	$(call if_changed_rule,cc_o_c)

$(obj)/blob.o: $(obj)/vdso.so

# The vDSO must be self-contained without dynamic relocations.
cmd_vdso_check = if $(READELF) -rW $@ | grep -v _NONE | grep -q " R_\w*_"; \
	then (echo >&2 "$@: dynamic relocations are not supported"; rm -f $@; /bin/false); fi

quiet_cmd_gflux_vdso = VDSOLD  $@
      cmd_gflux_vdso = $(LD) -shared --hash-style=both -Bsymbolic --no-undefined \
	-z noexecstack -z max-page-size=4096 -soname linux-vdso.so.1 \
	-T $(GFLUX_VDSO_LDS) --version-script=$(GFLUX_ROOT)/guest/arch/gflux/vdso/vdso.map \
	-o $@ $(obj)/vclock_gettime.o $(obj)/gate.o; $(OBJCOPY) -S $@; $(cmd_vdso_check)

$(obj)/vdso.so: $(obj)/vclock_gettime.o $(obj)/gate.o \
		$(GFLUX_VDSO_LDS) $(GFLUX_ROOT)/guest/arch/gflux/vdso/vdso.map FORCE
	$(call if_changed,gflux_vdso)
