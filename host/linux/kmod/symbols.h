/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _GFLUX_KMOD_SYMBOLS_H
#define _GFLUX_KMOD_SYMBOLS_H

#include "compat/mm.h"

struct mm_walk;
struct mm_walk_ops;
struct pt_regs;

int gflux_symbols_init(void);
unsigned long gflux_lookup_symbol(const char *name);

/* Host kernel symbols resolved during module initialization. */
extern int (*gflux_walk_page_vma)(struct vm_area_struct *vma,
				 const struct mm_walk_ops *ops, void *private);
extern int (*gflux_smaps_pte_range)(pmd_t *pmd, unsigned long start,
				   unsigned long end, struct mm_walk *walk);
extern long (*gflux_sys_execve)(struct pt_regs *regs);
extern struct mm_struct *(*gflux_alloc_app_mm)(void);
extern struct mm_struct *(*gflux_dup_mm)(struct task_struct *task,
					struct mm_struct *oldmm);
extern void (*gflux_switch_mm_irqs_off)(struct mm_struct *prev,
				       struct mm_struct *next,
				       struct task_struct *task);
extern void (*gflux_flush_tlb_mm_range)(struct mm_struct *mm,
				       unsigned long start, unsigned long end,
				       unsigned int stride_shift,
				       bool freed_tables);
#ifdef CONFIG_SCHED_MM_CID
extern void (*gflux_sched_mm_cid_before_execve)(struct task_struct *task);
#endif
#ifdef CONFIG_MEMBARRIER
extern void (*gflux_membarrier_update_current_mm)(struct mm_struct *mm);
#endif
extern const struct vm_special_mapping *gflux_vdso_mapping;
extern const struct vm_special_mapping *gflux_vvar_mapping;
extern const struct vm_special_mapping *gflux_vclock_mapping;
extern const struct vm_operations_struct *gflux_vma_dummy_vm_ops;
extern struct vm_area_struct *(*gflux_install_special_mapping)(struct mm_struct *,
	unsigned long, unsigned long, vm_flags_t, const struct vm_special_mapping *);
extern gflux_host_munmap_fn gflux_do_munmap;


#endif /* _GFLUX_KMOD_SYMBOLS_H */
