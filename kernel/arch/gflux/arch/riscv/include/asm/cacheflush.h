/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_FLUX_RISCV_CACHEFLUSH_H
#define _ASM_FLUX_RISCV_CACHEFLUSH_H

struct mm_struct;

void flush_icache_range(unsigned long start, unsigned long end);
#define flush_icache_range flush_icache_range
void flush_icache_mm(struct mm_struct *mm, bool local);

#include <asm-generic/cacheflush.h>

#endif /* _ASM_FLUX_RISCV_CACHEFLUSH_H */
