/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_GFLUX_PGTABLE_COMPAT_H
#define _ASM_GFLUX_PGTABLE_COMPAT_H

/* The zero page must reside in LibOS RAM, outside the host ELF's BSS. */
#define __HAVE_COLOR_ZERO_PAGE
extern unsigned long zero_page_mask;

/* Linux 7.2 supplies mk_pte() and tests architecture capability markers. */
#undef mk_pte
#define pmd_dirty pmd_dirty

#endif
