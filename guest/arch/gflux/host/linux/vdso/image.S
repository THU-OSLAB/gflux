/* SPDX-License-Identifier: GPL-2.0 */
	.section .rodata
	.balign 4096
	.globl gflux_vdso_start, gflux_vdso_end
gflux_vdso_start:
	.incbin "arch/gflux/host/linux/vdso/vdso.so"
	.balign 4096
gflux_vdso_end:
	.section .note.GNU-stack,"",@progbits
