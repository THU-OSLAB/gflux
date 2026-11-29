/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_GFLUX_MM_HOOKS_H
#define _ASM_GFLUX_MM_HOOKS_H

#ifdef CONFIG_GFLUX_HOST_LINUX
#include <asm/host_mm.h>
#endif
#include <asm/tlbflush.h>
#ifndef CONFIG_GFLUX_HOST_LINUX
#include <asm/aspace.h>
#include <asm/runtime.h>
#endif

#ifdef CONFIG_GFLUX_HOST_LINUX
int gflux_init_host_mm(struct mm_struct *mm, bool for_fork);
void gflux_release_host_mm(struct mm_struct *mm);

#ifdef CONFIG_GFLUX_HOST_LINUX_FAULT_REPAIR
void gflux_prepare_fork_projection(struct mm_struct *mm);
#else
static inline void gflux_prepare_fork_projection(struct mm_struct *mm)
{
}
#endif

/*
 * Acquire the parent alias gate with both gflux mmap write locks held, before
 * copy_page_range establishes COW PTEs. The child slot has no host mm yet:
 * failed VMA admission must not copy a potentially huge host reservation tree.
 */
static inline int arch_dup_mmap_prepare(struct mm_struct *oldmm,
					struct mm_struct *mm)
{
	return gflux_init_host_mm(mm, true);
}
#define arch_dup_mmap_prepare arch_dup_mmap_prepare

static inline int arch_dup_mmap(struct mm_struct *oldmm, struct mm_struct *mm)
{
	int ret;

	/* All gflux VMAs and PTEs are copied; the gate still protects COW. */
	ret = gflux_host_mm_fork_alias_begin(mm->context.proc_key);
	if (!ret)
		gflux_prepare_fork_projection(mm);
	return ret;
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
	int ret;

	if (mm->context.proc_key <= 0) {
		flush_tlb_mm(oldmm);
		return error;
	}
	if (error) {
		gflux_release_host_mm(mm);
		return error;
	}
	ret = gflux_host_mm_fork_alias_end(mm->context.proc_key);
	if (ret) {
		gflux_release_host_mm(mm);
		flush_tlb_mm(oldmm);
	}
	return ret;
}
#define arch_dup_mmap_finish arch_dup_mmap_finish

static inline void arch_exit_mmap(struct mm_struct *mm)
{
	/* Revoke before unmap_vmas frees pages; kernel projections stay usable. */
	if (mm->context.proc_key > 0)
		BUG_ON(gflux_host_mm_unalias_user_mm(mm->context.proc_key));
}

static inline void arch_unmap(struct mm_struct *mm, unsigned long start,
			      unsigned long end)
{
#ifdef CONFIG_GFLUX_HOST_LINUX_FAULT_REPAIR
	/* Retire admission even when the removed VMA has no present PTEs. */
	gflux_flush_tlb_gather(mm, start, end);
#endif
}
#else
static inline int arch_dup_mmap(struct mm_struct *oldmm, struct mm_struct *mm)
{
	/* Child set_ptes commits into its already-created host root. Generic
	 * dup_mmap() calls flush_tlb_mm(oldmm) before unlocking the parent, on
	 * both success and failure; no second host fork transaction is needed.
	 */
	if (!mm->context.aspace_handle)
		return -EINVAL;
	return gflux_runtime_fork(oldmm, mm);
}

static inline void arch_exit_mmap(struct mm_struct *mm)
{
	BUG_ON(gflux_aspace_invalidate(mm, 0, TASK_SIZE));
}

static inline void arch_unmap(struct mm_struct *mm, unsigned long start,
			      unsigned long end)
{
	BUG_ON(gflux_aspace_invalidate(mm, start, end));
}
#endif
/* Applications run on their own page tables; no architecture policy
 * restricts VMA access beyond the page-table permissions.
 */
static inline bool arch_vma_access_permitted(struct vm_area_struct *vma,
					     bool write, bool execute,
					     bool foreign)
{
	return true;
}

#endif /* _ASM_GFLUX_MM_HOOKS_H */
