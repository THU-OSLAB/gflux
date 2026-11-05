// SPDX-License-Identifier: GPL-2.0
#include <linux/mm.h>
#include "compat/symbols.h"
#include "arch_mm.h"

static void (*native_flush)(struct mm_struct *, unsigned long, unsigned long,
			    unsigned int);
static void flush_range(struct mm_struct *mm, unsigned long start,
			unsigned long end, unsigned int shift, bool freed)
{
	native_flush(mm, start, end, 1U << shift);
}

void *flux_arch_tlb_flush_resolve(void)
{
	native_flush = (void *)flux_lookup_symbol("flush_tlb_mm_range");
	return native_flush ? flush_range : NULL;
}
