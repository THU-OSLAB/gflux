/* SPDX-License-Identifier: GPL-2.0 */
#include <linux/linkage.h>
#include <asm/page.h>

	.text

/* Use integer stores only; s11 and the caller's floating-point state stay live. */
SYM_FUNC_START(flux_riscv_clear_page)
	li t0, PAGE_SIZE
	add t0, a0, t0
.Lclear_page:
	sd zero, 0(a0)
	sd zero, 8(a0)
	sd zero, 16(a0)
	sd zero, 24(a0)
	sd zero, 32(a0)
	sd zero, 40(a0)
	sd zero, 48(a0)
	sd zero, 56(a0)
	addi a0, a0, 64
	bltu a0, t0, .Lclear_page
	ret
SYM_FUNC_END(flux_riscv_clear_page)

	.section .note.GNU-stack,"",@progbits
