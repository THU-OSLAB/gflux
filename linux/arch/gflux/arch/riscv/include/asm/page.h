/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_FLUX_RISCV_PAGE_H
#define _ASM_FLUX_RISCV_PAGE_H

#ifndef __ASSEMBLY__
/* Clear exactly one page of writable, page-aligned ordinary RAM. */
void flux_riscv_clear_page(void *page);
#define clear_page(page) flux_riscv_clear_page(page)
#endif

#include_next <asm/page.h>

#endif
