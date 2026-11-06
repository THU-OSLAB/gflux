/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_GFLUX_PAGE_DEFS_H
#define _ASM_GFLUX_PAGE_DEFS_H

#define PAGE_SHIFT 12
#define PAGE_SIZE (_AC(1, UL) << PAGE_SHIFT)
#define PAGE_MASK (~(PAGE_SIZE - 1))

#endif
