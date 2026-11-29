// SPDX-License-Identifier: GPL-2.0

#define pr_fmt(fmt) "gflux_symbols: " fmt

#include <linux/kallsyms.h>
#include <linux/kprobes.h>
#include <linux/version.h>

#include "mm/lifecycle.h"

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

const struct vm_special_mapping *gflux_vdso_mapping;
const struct vm_special_mapping *gflux_vvar_mapping;
const struct vm_special_mapping *gflux_vclock_mapping;
const struct vm_operations_struct *gflux_vma_dummy_vm_ops;
struct vm_area_struct *(*gflux_install_special_mapping)(struct mm_struct *,
	unsigned long, unsigned long, vm_flags_t, const struct vm_special_mapping *);
gflux_host_munmap_fn gflux_do_munmap;
long (*gflux_sys_execve)(struct pt_regs *);
struct mm_struct *(*gflux_alloc_app_mm)(void);
struct mm_struct *(*gflux_dup_mm)(struct task_struct *,
				 struct mm_struct *);
void (*gflux_switch_mm_irqs_off)(struct mm_struct *, struct mm_struct *,
			 struct task_struct *);
void (*gflux_flush_tlb_mm_range)(struct mm_struct *, unsigned long,
				 unsigned long, unsigned int, bool);
#ifdef CONFIG_SCHED_MM_CID
void (*gflux_sched_mm_cid_before_execve)(struct task_struct *);
#endif
#ifdef CONFIG_MEMBARRIER
void (*gflux_membarrier_update_current_mm)(struct mm_struct *);
#endif

static void *gflux_resolve_dup_mm_symbol(void)
{
	static const char * const candidates[] = {
		"dup_mm",
		"dup_mm.constprop.0",
		"dup_mm.constprop.1",
		"dup_mm.constprop.2",
	};
	struct kprobe dup_mm_kp = {};
	void *dup_mm;
	int i;

	for (i = 0; i < ARRAY_SIZE(candidates); i++) {
		dup_mm = (void *)gflux_lookup_symbol(candidates[i]);
		if (dup_mm)
			return dup_mm;

		dup_mm_kp.symbol_name = candidates[i];
		if (register_kprobe(&dup_mm_kp))
			continue;
		dup_mm = dup_mm_kp.addr;
		unregister_kprobe(&dup_mm_kp);
		if (dup_mm)
			return dup_mm;
	}

	pr_err("failed to resolve dup_mm symbol\n");
	return NULL;
}

int __init gflux_symbols_init(void)
{
	void **sys_call_table;
#if LINUX_VERSION_CODE >= KERNEL_VERSION(5, 7, 0)
	struct kprobe kp = { .symbol_name = "kallsyms_lookup_name" };
	int err;

	err = register_kprobe(&kp);
	if (err)
		return err;
	gflux_kallsyms_lookup_name = (gflux_lookup_name_fn)kp.addr;
	unregister_kprobe(&kp);
#endif

	sys_call_table = (void **)gflux_lookup_symbol("sys_call_table");
	if (!sys_call_table) {
		pr_err("failed to resolve sys_call_table symbol\n");
		return -ENOENT;
	}
	gflux_sys_execve = sys_call_table[__NR_execve];
	if (!gflux_sys_execve) {
		pr_err("failed to resolve sys_execve symbol\n");
		return -ENOENT;
	}

	/* Optional: no cache when the host does not expose this helper. */
	gflux_vvar_mapping = (void *)gflux_lookup_symbol("vvar_mapping");
	if (!gflux_vvar_mapping)
		gflux_vvar_mapping = (void *)gflux_lookup_symbol("vdso_vvar_mapping");
	gflux_vclock_mapping = (void *)gflux_lookup_symbol("vvar_vclock_mapping");
	gflux_vma_dummy_vm_ops = (void *)gflux_lookup_symbol("vma_dummy_vm_ops");
	gflux_vdso_mapping = (void *)gflux_lookup_symbol("vdso_mapping");
	gflux_do_munmap = (void *)gflux_lookup_symbol("do_munmap");
	gflux_install_special_mapping =
		(void *)gflux_lookup_symbol("_install_special_mapping");
	gflux_alloc_app_mm = (void *)gflux_lookup_symbol("mm_alloc");
	gflux_dup_mm = gflux_resolve_dup_mm_symbol();
	if (!gflux_dup_mm)
		return -ENOENT;

	gflux_switch_mm_irqs_off =
		(void *)gflux_lookup_symbol(GFLUX_SWITCH_MM_SYMBOL);
	if (!gflux_switch_mm_irqs_off) {
		pr_err("failed to resolve switch_mm_irqs_off symbol\n");
		return -ENOENT;
	}

	gflux_flush_tlb_mm_range =
		(void *)gflux_lookup_symbol("flush_tlb_mm_range");
	if (!gflux_flush_tlb_mm_range) {
		pr_err("failed to resolve flush_tlb_mm_range symbol\n");
		return -ENOENT;
	}

	gflux_walk_page_vma = (void *)gflux_lookup_symbol("walk_page_vma");
	gflux_smaps_pte_range =
		(void *)gflux_lookup_symbol("smaps_pte_range");
	if (gflux_walk_page_vma && gflux_smaps_pte_range) {
		gflux_smaps_walk_ops.pmd_entry = gflux_smaps_pte_range;
		pr_info("application-only smaps fast path enabled\n");
	} else {
		pr_warn("application-only smaps fast path unavailable\n");
	}

#ifdef CONFIG_SCHED_MM_CID
	gflux_sched_mm_cid_before_execve =
		(void *)gflux_lookup_symbol("sched_mm_cid_before_execve");
	if (!gflux_sched_mm_cid_before_execve) {
		pr_err("failed to resolve scheduler mm CID symbols\n");
		return -ENOENT;
	}
#endif

#ifdef CONFIG_MEMBARRIER
	gflux_membarrier_update_current_mm =
		(void *)gflux_lookup_symbol("membarrier_update_current_mm");
	if (!gflux_membarrier_update_current_mm) {
		pr_err("failed to resolve membarrier_update_current_mm symbol\n");
		return -ENOENT;
	}
#endif

	return 0;
}
