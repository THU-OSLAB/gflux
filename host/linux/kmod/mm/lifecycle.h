#ifndef _GFLUX_KMOD_MM_LIFECYCLE_H
#define _GFLUX_KMOD_MM_LIFECYCLE_H

#include <linux/atomic.h>
#include <linux/cred.h>
#include <linux/fcntl.h>
#include <linux/fs.h>
#include <linux/hugetlb.h>
#include <linux/kernel.h>
#include <linux/kprobes.h>
#include <linux/list.h>
#include <linux/mm.h>
#include <linux/mman.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/pagewalk.h>
#include <linux/pid.h>
#include <linux/random.h>
#include <linux/rculist.h>
#include <linux/sched.h>
#include <linux/sched/mm.h>
#include <linux/sched/signal.h>
#include <linux/slab.h>
#include <linux/syscalls.h>
#include <linux/uaccess.h>

#include <asm/mmu_context.h>
#include <asm/syscall.h>
#include <gflux/linux/layout.h>

#include "../chardev.h"
#include "hook.h"
#include "../mm.h"
#include "arch/x86/memory.h"
#include "symbols.h"

/* VMA snapshots and smaps accounting. */
struct gflux_mm_range {
	unsigned long start;
	unsigned long end;
	unsigned long pgoff;
	unsigned long flags;
	struct file *file;
	struct list_head list;
};

#define GFLUX_SMAPS_PSS_SHIFT 12

/* Per-process alias gate state. */
enum gflux_alias_state {
	GFLUX_ALIAS_STATE_NONE,
	GFLUX_ALIAS_STATE_PENDING,
	GFLUX_ALIAS_STATE_COPYING,
	GFLUX_ALIAS_STATE_ACTIVE,
};

/* Context registry and process-slot allocation. */
extern struct list_head gflux_mm_ctx_registry;
extern struct mutex gflux_mm_ctx_registry_lock;
extern struct kmem_cache *gflux_proc_cache;

int gflux_app_bind(struct gflux_proc *proc);
void gflux_app_unbind(struct gflux_proc *proc);

/* Alias address classification. */
static inline bool gflux_kernel_alias(unsigned long addr)
{
	return addr >= GFLUX_VMALLOC_START && addr < GFLUX_VMALLOC_END;
}

/* VMA snapshots and smaps accounting. */
extern struct mm_walk_ops gflux_smaps_walk_ops;
extern void gflux_mm_ranges_clear(struct list_head *head);
extern bool gflux_mm_range_list_overlaps(struct list_head *head,
					unsigned long start, unsigned long end);
extern struct gflux_mm_range *gflux_mm_range_from_vma(struct vm_area_struct *vma,
						    gfp_t gfp);
extern int gflux_mm_record_base_maps(struct gflux_mm_ctx *ctx,
				    struct mm_struct *mm);
extern void gflux_mm_ctx_reset_ranges(struct gflux_mm_ctx *ctx);

/* Process-slot lifetime and accounting. */
extern struct gflux_proc *gflux_proc_alloc(gfp_t flags);
extern void gflux_proc_free(struct gflux_proc *proc);
extern void gflux_proc_init(struct gflux_proc *proc, int count,
			   struct mm_struct *mm);
extern void gflux_proc_release(struct gflux_mm_ctx *ctx, int proc_key,
			      struct gflux_proc *proc);
extern void gflux_proc_save_stats(struct gflux_proc *proc,
				 const struct task_struct *task);
extern void gflux_proc_restore_stats(const struct gflux_proc *proc,
				    struct task_struct *task);
extern struct gflux_proc *gflux_proc_get_by_key(struct gflux_mm_ctx *ctx,
					      int proc_key);

/* Alias reservations and fork serialization. */
extern void gflux_alias_locks_init(void);
extern bool gflux_alias_reservation_vma(const struct vm_area_struct *vma);
extern unsigned long gflux_alias_reserve_range(unsigned long uva,
					      unsigned long len, bool shared,
					      bool replace);
extern int gflux_alias_gate_acquire_mm(struct gflux_mm_ctx *ctx,
				      struct mm_struct *mm);
extern int gflux_alias_gate_release(struct gflux_mm_ctx *ctx,
				   struct mm_struct *mm);

/* Inactive execution-MM cache. */
extern struct mm_struct *gflux_fork_mm_get(struct gflux_mm_ctx *ctx,
					  struct mm_struct *parent);
extern bool gflux_fork_mm_put(struct gflux_mm_ctx *ctx, struct gflux_proc *proc);
extern void gflux_fork_mm_drain(struct gflux_mm_ctx *ctx);

/* Runtime stack setup. */
extern void gflux_remap_stack(void);

#endif /* _GFLUX_KMOD_MM_LIFECYCLE_H */
