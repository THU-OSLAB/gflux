/* SPDX-License-Identifier: GPL-2.0 */
#include <linux/linkage.h>

.text
.option norelax
SYM_FUNC_START(host_syscall)
	li t0, 0x100000
	bgeu a0, t0, flux_riscv_legacy_syscall
	mv t0, a0
	mv a0, a1
	mv a1, a2
	mv a2, a3
	mv a3, a4
	mv a4, a5
	mv a5, a6
	mv a7, t0
	ecall
	ret
SYM_FUNC_END(host_syscall)
.section .note.GNU-stack,"",@progbits
