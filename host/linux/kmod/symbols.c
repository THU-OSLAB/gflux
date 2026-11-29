// SPDX-License-Identifier: GPL-2.0

#define pr_fmt(fmt) "gflux_symbols: " fmt

#include <linux/kallsyms.h>
#include <linux/kprobes.h>
#include <linux/version.h>

#include "symbols.h"

#if LINUX_VERSION_CODE >= KERNEL_VERSION(5, 7, 0)
typedef unsigned long (*gflux_lookup_name_fn)(const char *name);
static gflux_lookup_name_fn gflux_kallsyms_lookup_name;
#endif

unsigned long gflux_lookup_symbol(const char *name)
{
#if LINUX_VERSION_CODE >= KERNEL_VERSION(5, 7, 0)
	return gflux_kallsyms_lookup_name(name);
#else
	return kallsyms_lookup_name(name);
#endif
}

pgd_t *gflux_kernel_pgd;

int __init gflux_symbols_init(void)
{
	struct mm_struct *kernel_mm;
#if LINUX_VERSION_CODE >= KERNEL_VERSION(5, 7, 0)
	struct kprobe kp = { .symbol_name = "kallsyms_lookup_name" };
	int err;

	err = register_kprobe(&kp);
	if (err)
		return err;
	gflux_kallsyms_lookup_name = (gflux_lookup_name_fn)kp.addr;
	unregister_kprobe(&kp);
#endif

	kernel_mm = (void *)gflux_lookup_symbol("init_mm");
	if (!kernel_mm)
		return -ENOENT;
	gflux_kernel_pgd = kernel_mm->pgd;
	return 0;
}
