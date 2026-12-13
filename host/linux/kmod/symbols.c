// SPDX-License-Identifier: GPL-2.0

#define pr_fmt(fmt) "gflux_symbols: " fmt

#include <linux/init.h>
#include <linux/kprobes.h>

#include "symbols.h"

/* kallsyms_lookup_name() is not exported; a kprobe resolves its address. */
static unsigned long (*lookup_name)(const char *name) __ro_after_init;

unsigned long gflux_lookup_symbol(const char *name)
{
	return lookup_name(name);
}

int __init gflux_symbols_init(void)
{
	struct kprobe kp = { .symbol_name = "kallsyms_lookup_name" };
	int err;

	err = register_kprobe(&kp);
	if (err)
		return err;
	lookup_name = (void *)kp.addr;
	unregister_kprobe(&kp);
	return 0;
}
