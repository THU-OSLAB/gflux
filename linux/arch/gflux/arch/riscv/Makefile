# SPDX-License-Identifier: GPL-2.0
UTS_MACHINE := riscv64
KBUILD_CFLAGS += -march=rv64gc -mabi=lp64d -mno-relax -msmall-data-limit=0
# s11 is the CPU base, independent of native and application TLS.
KBUILD_CFLAGS += -ffixed-s11
# Keep the native LP64D interface while forbidding FP use inside kernel C.
# The object audit also rejects explicit FP operations that bypass fixed regs.
KBUILD_CFLAGS += $(foreach reg,$(shell seq 0 31),-ffixed-f$(reg))
# The final kernel object localizes internal symbols, as in the x86 build.
KBUILD_CFLAGS += -fno-semantic-interposition
KBUILD_CFLAGS += -include $(srctree)/arch/gflux/arch/riscv/include/asm/kernel_abi.h
KBUILD_CFLAGS_MODULE += -fno-pic -mcmodel=medany
KBUILD_AFLAGS += -march=rv64gc -mabi=lp64d -mno-relax -msmall-data-limit=0
# Generic LDS macros align their location counter, but ld -r does not preserve
# that requirement in sh_addralign. Retain it for the final PIC runtime link.
FLUX_OBJCOPY_ALIGN_FLAGS := --set-section-alignment .rodata=4096 \
	--set-section-alignment .init.text=4096 \
	--set-section-alignment .init.data=16 \
	--set-section-alignment .data..percpu=4096
# Native ISA primitives follow Flux overrides and precede asm-generic fallbacks.
FLUX_NATIVE_INCLUDES := -I$(srctree)/arch/riscv/include
