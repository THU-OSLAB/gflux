/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _FLUX_KMOD_SYMBOLS_H
#define _FLUX_KMOD_SYMBOLS_H

#include "compat/mm.h"

struct mm_walk;
struct mm_walk_ops;
struct pt_regs;

int flux_symbols_init(void);
unsigned long flux_lookup_symbol(const char *name);

/* Host kernel symbols resolved during module initialization. */
extern int (*flux_walk_page_vma)(struct vm_area_struct *vma,
				 const struct mm_walk_ops *ops, void *private);
extern int (*flux_smaps_pte_range)(pmd_t *pmd, unsigned long start,
				   unsigned long end, struct mm_walk *walk);
extern long (*flux_sys_execve)(struct pt_regs *regs);
extern struct mm_struct *(*flux_alloc_app_mm)(void);
extern struct mm_struct *(*flux_dup_mm)(struct task_struct *task,
					struct mm_struct *oldmm);
extern void (*flux_switch_mm_irqs_off)(struct mm_struct *prev,
				       struct mm_struct *next,
				       struct task_struct *task);
extern void (*flux_flush_tlb_mm_range)(struct mm_struct *mm,
				       unsigned long start, unsigned long end,
				       unsigned int stride_shift,
				       bool freed_tables);
#ifdef CONFIG_SCHED_MM_CID
extern void (*flux_sched_mm_cid_before_execve)(struct task_struct *task);
#endif
#ifdef CONFIG_MEMBARRIER
extern void (*flux_membarrier_update_current_mm)(struct mm_struct *mm);
#endif
extern const struct vm_special_mapping *flux_vdso_mapping;
extern const struct vm_special_mapping *flux_vvar_mapping;
extern const struct vm_special_mapping *flux_vclock_mapping;
extern const struct vm_operations_struct *flux_vma_dummy_vm_ops;
extern struct vm_area_struct *(*flux_install_special_mapping)(struct mm_struct *,
	unsigned long, unsigned long, vm_flags_t, const struct vm_special_mapping *);
extern flux_host_munmap_fn flux_do_munmap;


#endif /* _FLUX_KMOD_SYMBOLS_H */
