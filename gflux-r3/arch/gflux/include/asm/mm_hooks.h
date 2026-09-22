/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_GFLUX_MM_HOOKS_H
#define _ASM_GFLUX_MM_HOOKS_H

#include <asm/fork_stats.h>
#include <asm/host_dev.h>
#include <asm/tlbflush.h>
#include <asm/aspace.h>
#include <asm/rewrite.h>
#include <asm/mpk_uaccess.h>

int gflux_init_host_mm(struct mm_struct *mm, bool for_fork);
void gflux_release_host_mm(struct mm_struct *mm);

#ifdef CONFIG_GFLUX_HOST_FAULT_REPAIR
void gflux_prepare_fork_projection(struct mm_struct *mm);
#else
static inline void gflux_prepare_fork_projection(struct mm_struct *mm)
{
}
#endif

/*
 * Acquire the parent alias gate with both gFlux mmap write locks held, before
 * copy_page_range establishes COW PTEs. The child slot has no host mm yet:
 * failed VMA admission must not copy a potentially huge host reservation tree.
 */
static inline int arch_dup_mmap_prepare(struct mm_struct *oldmm,
					struct mm_struct *mm)
{
	u64 start;
	int ret;

	start = gflux_fork_stats_start();
	ret = gflux_init_host_mm(mm, true);
	gflux_fork_stats_end(GFLUX_FORK_PREPARE, start);
#ifdef CONFIG_GFLUX_FORK_STATS
	mm->context.fork_copy_start = ret ? 0 : gflux_fork_stats_start();
#endif
	return ret;
}
#define arch_dup_mmap_prepare arch_dup_mmap_prepare

static inline int arch_dup_mmap(struct mm_struct *oldmm, struct mm_struct *mm)
{
	/* Child set_ptes commits into its already-created r0 root. Generic
	 * dup_mmap() calls flush_tlb_mm(oldmm) before unlocking the parent, on
	 * both success and failure; no second host fork transaction is needed.
	 */
	return mm->context.aspace_handle ? gflux_rewrite_clone(oldmm, mm) : -EINVAL;
}

/*
 * Finish under the parent mmap write lock. A rejected fork releases its slot
 * before exit_mmap: there is no child host mm whose aliases need revocation.
 * On success the gate has already flushed downgraded parent host PTEs, so
 * unchanged aliases survive fork. Other TLB flushes keep normal revocation.
 */
static inline int arch_dup_mmap_finish(struct mm_struct *oldmm,
				       struct mm_struct *mm, int error)
{
	/* The copied Linux generic dup_mmap already performs the parent flush. */
	return error;
}
#define arch_dup_mmap_finish arch_dup_mmap_finish

static inline void arch_exit_mmap(struct mm_struct *mm)
{
	gflux_uaccess_destroy(mm);
	BUG_ON(gflux_aspace_invalidate(mm, 0, TASK_SIZE));
}

static inline void arch_unmap(struct mm_struct *mm, unsigned long start,
			      unsigned long end)
{
	BUG_ON(gflux_aspace_invalidate(mm, start, end));
#ifdef CONFIG_GFLUX_HOST_FAULT_REPAIR
	/* Retire admission even when the removed VMA has no present PTEs. */
	gflux_flush_tlb_gather(mm, start, end);
#endif
}

static inline bool arch_vma_access_permitted(struct vm_area_struct *vma,
					     bool write, bool execute,
					     bool foreign)
{
	/* A forced writable GUP must not bypass executable-byte validation. */
	if (write && (vma->vm_flags & VM_EXEC))
		return false;
	return !gflux_rewrite_conflicts(vma->vm_mm, vma->vm_start, vma->vm_end);
}

#endif /* _ASM_GFLUX_MM_HOOKS_H */
