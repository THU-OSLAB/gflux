# SPDX-License-Identifier: GPL-2.0
out := arch/gflux/include/generated/asm
uapi := arch/gflux/include/generated/uapi/asm
.PHONY: all
all:
	@mkdir -p $(out) $(uapi)
	@printf '#include <uapi/asm/unistd.h>\n' > $(out)/syscalls_64.h
	@cp $(srctree)/arch/gflux/arch/riscv/include/uapi/asm/unistd.h $(uapi)/unistd_64.h
