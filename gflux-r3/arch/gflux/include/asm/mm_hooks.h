/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_GFLUX_MM_HOOKS_H
#define _ASM_GFLUX_MM_HOOKS_H

#include <asm/tlbflush.h>
#include <asm/aspace.h>
#include <asm/rewrite.h>
#include <asm/mpk_uaccess.h>
#include <asm/xol.h>
#include <asm/mm_probe.h>
#include <asm/runtime.h>

#define arch_dup_mmap_begin arch_dup_mmap_begin
static inline void arch_dup_mmap_begin(struct mm_struct *oldmm,
				       struct mm_struct *mm)
{
	u64 stamp = gflux_mm_probe_begin();

	/* Rewrite publication can fault: transaction lock precedes mmap_lock. */
	mutex_lock(&oldmm->context.host_rewrite_mutex);
	gflux_mm_probe_end(GFLUX_MM_FORK_WAIT, stamp);
#ifdef CONFIG_GFLUX_MM_PROBE
	mm->context.fork_probe_start = gflux_mm_probe_begin();
	gflux_mm_probe_mmap_enter();
#endif
	WRITE_ONCE(mm->context.exec_fork_source, oldmm);
}

#define arch_dup_mmap_end arch_dup_mmap_end
static inline void arch_dup_mmap_end(struct mm_struct *oldmm,
				     struct mm_struct *mm)
{
#ifdef CONFIG_GFLUX_MM_PROBE
	gflux_mm_probe_end(GFLUX_MM_FORK_MMAP, mm->context.fork_probe_start);
	gflux_mm_probe_mmap_leave();
	mm->context.fork_probe_start = 0;
#endif
	WRITE_ONCE(mm->context.exec_fork_source, NULL);
	mutex_unlock(&oldmm->context.host_rewrite_mutex);
}

static inline int arch_dup_mmap(struct mm_struct *oldmm, struct mm_struct *mm)
{
	int error;

	/* Child set_ptes commits into its already-created r0 root. Generic
	 * dup_mmap() calls flush_tlb_mm(oldmm) before unlocking the parent, on
	 * both success and failure; no second host fork transaction is needed.
	 */
	if (!mm->context.aspace_handle)
		return -EINVAL;
	error = gflux_rewrite_clone(oldmm, mm);
	return error ?: gflux_runtime_fork(oldmm, mm);
}

static inline void arch_exit_mmap(struct mm_struct *mm)
{
	gflux_uaccess_destroy(mm);
	BUG_ON(gflux_aspace_invalidate(mm, 0, TASK_SIZE));
}

static inline void arch_unmap(struct mm_struct *mm, unsigned long start,
			      unsigned long end)
{
	BUG_ON(gflux_aspace_invalidate(mm, start, end));
}

static inline bool arch_vma_access_permitted(struct vm_area_struct *vma,
					     bool write, bool execute,
					     bool foreign)
{
	/* A forced writable GUP must not modify directly executable bytes.
	 * XOL mappings remain hardware NX: writes (including demand/COW faults)
	 * cannot bypass snapshot validation. Publishing them as direct RX still
	 * requires exclusive backing with no outstanding writable references.
	 */
	if (write && (vma->vm_flags & VM_EXEC) && !gflux_xol_required(vma->vm_flags))
		return false;
	return !gflux_rewrite_conflicts(vma->vm_mm, vma->vm_start, vma->vm_end);
}

#endif /* _ASM_GFLUX_MM_HOOKS_H */
