// SPDX-License-Identifier: GPL-2.0
/* Linux mm internals used by the detach backend. Linux selects the PCID
 * and owns page-table accounting, TLB generations and mm_cpumask.
 */
#include <linux/mm.h>
#include <linux/pagemap.h>
#include <gflux/linux/layout.h>
#include <linux/sched/mm.h>
#include <linux/sched/task.h>
#include "mm.h"
#include "symbols.h"

static int (*copy_p4d)(struct vm_area_struct *, struct vm_area_struct *,
		       pgd_t *, pgd_t *, unsigned long, unsigned long) __ro_after_init;
static struct mm_struct *(*alloc_mm)(void) __ro_after_init;
static void (*switch_mm_locked)(struct mm_struct *, struct mm_struct *,
				struct task_struct *) __ro_after_init;
#ifdef CONFIG_MEMBARRIER
static void (*update_barrier)(struct mm_struct *) __ro_after_init;
#endif
#ifdef CONFIG_SCHED_MM_CID
static void (*cid_put)(struct task_struct *) __ro_after_init;
static void (*cid_get)(struct task_struct *) __ro_after_init;
#endif

int __init gflux_mm_init(void)
{
	/* Optional Linux fork primitive. Some builds inline it. */
	copy_p4d = (void *)gflux_lookup_symbol("copy_p4d_range");
	alloc_mm = (void *)gflux_lookup_symbol("mm_alloc");
	if (!alloc_mm)
		return -ENOENT;
	switch_mm_locked = (void *)gflux_lookup_symbol("switch_mm_irqs_off");
	if (!switch_mm_locked)
		return -ENOENT;
#ifdef CONFIG_MEMBARRIER
	update_barrier = (void *)gflux_lookup_symbol("membarrier_update_current_mm");
	if (!update_barrier)
		return -ENOENT;
#endif
#ifdef CONFIG_SCHED_MM_CID
	cid_put = (void *)gflux_lookup_symbol("sched_mm_cid_before_execve");
	cid_get = (void *)gflux_lookup_symbol("sched_mm_cid_after_execve");
	if (!cid_put || !cid_get)
		return -ENOENT;
#endif
	return 0;
}

struct mm_struct *gflux_mm_alloc(struct mm_struct *control_mm)
{
	struct mm_struct *mm = alloc_mm();

	if (!mm)
		return NULL;
	/* An empty mm has no inherited VMA or user page. Retain only the
	 * address layout needed by the host's mmap implementation.
	 */
	mm->task_size = control_mm->task_size;
	mm->mmap_base = control_mm->mmap_base;
	mm->mmap_legacy_base = control_mm->mmap_legacy_base;
	mm->get_unmapped_area = control_mm->get_unmapped_area;
	mm->def_flags = 0;
	return mm;
}

void gflux_mm_switch(struct mm_struct *next, struct gflux_attachment *a)
{
	struct mm_struct *prev = current->mm;

	lockdep_assert_preemption_disabled();
#ifdef CONFIG_SCHED_MM_CID
	/* Only control userspace has an rseq area. Drop its CID once,
	 * and restore it when the worker finally returns to the control mm.
	 */
	if (prev == a->origin) {
		a->cid = READ_ONCE(current->mm_cid_active);
		if (a->cid)
			cid_put(current);
	}
#endif
	task_lock(current);
	local_irq_disable();
	current->mm = current->active_mm = next;
#ifdef CONFIG_MEMBARRIER
	update_barrier(next);
#endif
	switch_mm_locked(prev, next, current);
	lru_gen_use_mm(next);
	local_irq_enable();
	task_unlock(current);
#ifdef CONFIG_SCHED_MM_CID
	if (next == a->origin && a->cid)
		cid_get(current);
#endif
}

/* A control request may construct a different aspace while a vCPU is
 * already bound. Keep its entry installed and restore the actual caller.
 */
void gflux_mm_attach(struct gflux_attachment *a, struct mm_struct *mm)
{
	a->origin = current->mm;
	if (mm == a->origin)
		return;
	preempt_disable();
	gflux_mm_switch(mm, a);
	preempt_enable();
}

void gflux_mm_detach(struct gflux_attachment *a)
{
	if (current->mm == a->origin)
		return;
	preempt_disable();
	gflux_mm_switch(a->origin, a);
	preempt_enable();
}

/* Fork only inherits existing translations of identical, shared runtime
 * objects. A missing PTE stays missing. Application VMAs and the control
 * process are excluded. Linux copies the PTEs and accounts each rmap.
 */
int gflux_inherit_runtime(struct mm_struct *dst)
{
	struct mm_struct *src = current->mm;
	VMA_ITERATOR(iter, dst, GFLUX_IMAGE_BASE);
	struct vm_area_struct *to;
	int ret = 0;

	if (!copy_p4d)
		return 0;
	mmap_write_lock(src);
	mmap_write_lock_nested(dst, SINGLE_DEPTH_NESTING);
	for_each_vma_range(iter, to, GFLUX_IMAGE_END) {
		unsigned long addr = to->vm_start, end = to->vm_end, next;
		struct vm_area_struct *from = vma_lookup(src, addr);

		if (!from || !to->vm_file || from->vm_file != to->vm_file ||
		    from->vm_start != addr || from->vm_end != end ||
		    from->vm_pgoff != to->vm_pgoff ||
		    pgprot_val(from->vm_page_prot) != pgprot_val(to->vm_page_prot) ||
		    is_cow_mapping(from->vm_flags) || from->anon_vma ||
		    !(from->vm_flags & VM_NOHUGEPAGE))
			continue;
		i_mmap_lock_read(to->vm_file->f_mapping);
		do {
			pgd_t *pgd = pgd_offset(src, addr);

			next = pgd_addr_end(addr, end);
			if (!pgd_none(*pgd))
				ret = copy_p4d(to, from, pgd_offset(dst, addr), pgd, addr, next);
			addr = next;
		} while (!ret && addr < end);
		i_mmap_unlock_read(to->vm_file->f_mapping);
		if (ret)
			break;
	}
	mmap_write_unlock(dst);
	mmap_write_unlock(src);
	return ret;
}
