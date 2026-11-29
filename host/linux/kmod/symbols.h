/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _GFLUX_KMOD_SYMBOLS_H
#define _GFLUX_KMOD_SYMBOLS_H

#include <linux/pgtable.h>

int gflux_symbols_init(void);
unsigned long gflux_lookup_symbol(const char *name);
extern pgd_t *gflux_kernel_pgd;

#endif /* _GFLUX_KMOD_SYMBOLS_H */
