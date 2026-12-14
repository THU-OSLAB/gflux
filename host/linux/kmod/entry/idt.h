/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _GFLUX_ENTRY_IDT_H
#define _GFLUX_ENTRY_IDT_H
#include <asm/pgtable_types.h>

int gflux_idt_init(void);
void gflux_idt_exit(void);
void gflux_map_kernel_half(pgd_t *root);
#endif
