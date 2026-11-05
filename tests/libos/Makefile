# SPDX-License-Identifier: GPL-2.0
# Included by arch/gflux/kernel/Makefile. Test sources stay in project tests/;
# objects/dependency files remain in the selected kernel O= directory.
gflux-test-y := fault fault_probe syscall
gflux-test-y += image
gflux-test-$(CONFIG_RSEQ) += rseq
gflux-test-$(CONFIG_PCI) += hostfs
gflux-test-$(CONFIG_SMP) += smp
gflux-test-$(CONFIG_GFLUX_IPI_BENCH) += ipi
gflux-test-$(CONFIG_STACKTRACE) += stacktrace
gflux-test-$(CONFIG_CRYPTO_JITTERENTROPY) += entropy
ifeq ($(CONFIG_DEVTMPFS),y)
gflux-test-$(CONFIG_LEGACY_PTYS) += devtmpfs
endif
obj-y += $(addprefix gflux-test-,$(addsuffix .o,$(gflux-test-y)))

$(obj)/gflux-test-%.o: $(srctree)/../tests/libos/%.c FORCE
	$(call if_changed_rule,cc_o_c)
$(obj)/gflux-test-fault_probe.o: $(srctree)/../tests/libos/fault_probe.S FORCE
	$(call if_changed_rule,as_o_S)
$(obj)/gflux-test-ipi.o: $(srctree)/../tests/libos/perf/ipi.c FORCE
	$(call if_changed_rule,cc_o_c)

# Other test C files are included by their owner under CONFIG_GFLUX_SELFTEST.
