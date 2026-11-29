// SPDX-License-Identifier: GPL-2.0
#include <linux/init.h>
#include <linux/mm.h>
#include <linux/string.h>

unsigned long zero_page_mask __ro_after_init;

void __init arch_setup_zero_pages(void)
{
	/* Bootmem allocated one page in the LibOS physical-memory window. */
	BUG_ON(!empty_zero_page);
	BUG_ON(memchr_inv(empty_zero_page, 0, PAGE_SIZE));
	zero_page_mask = 0;
}
