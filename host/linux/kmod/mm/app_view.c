// SPDX-License-Identifier: GPL-2.0
/* Inactive application roots project admitted user aliases. A trusted-mm
 * invalidation must revoke secondary PTEs before a source pin can be retired.
 */
#include <linux/mmu_notifier.h>
#include <gflux/linux/layout.h>
#include "../switcher.h"
#include "alias.h"

struct gflux_app_view {
	struct mmu_interval_notifier notifier;
	struct mm_struct *root;
	int key;
	struct mutex lock;
	struct xarray pins;
	unsigned long published;
	unsigned long revoked;
	unsigned long executable_publications;
};

/* Direct kmod PTE edits are serialized by the trusted mm's alias lock. */
static DEFINE_XARRAY(app_views);

static vm_fault_t app_missing(const struct vm_special_mapping *sm,
			     struct vm_area_struct *vma, struct vm_fault *vmf)
{
	return VM_FAULT_SIGBUS;
}

static const struct vm_special_mapping app_mapping = {
	.name = "[gflux-application]",
	.fault = app_missing,
};

static void revoke_locked(struct gflux_app_view *view, unsigned long start,
			  unsigned long end)
{
	unsigned long index = start >> PAGE_SHIFT;
	unsigned long last = (end - 1) >> PAGE_SHIFT;
	struct gflux_alias_source *pin;

	if (!xa_find(&view->pins, &index, last, XA_PRESENT))
		return;
	mmap_write_lock_nested(view->root, SINGLE_DEPTH_NESTING);
	xa_for_each_range(&view->pins, index, pin, index, last) {
		unsigned long addr = index << PAGE_SHIFT;
		struct vm_area_struct *vma = vma_lookup(view->root, addr);

		if (vma)
			gflux_compat_zap_vma_ptes(vma, addr, PAGE_SIZE);
		pr_debug("app leaf revoked: va=%#lx exec=%u write=%u key=%d\n", addr,
			 xa_get_mark(&view->pins, index, XA_MARK_0),
			 xa_get_mark(&view->pins, index, XA_MARK_1), view->key);
	}
	/* The pages may be reused only after no CPU can still translate to them. */
	gflux_switcher_flush(view->root);
	index = start >> PAGE_SHIFT;
	xa_for_each_range(&view->pins, index, pin, index, last) {
		xa_erase(&view->pins, index);
		gflux_alias_source_put(pin);
		view->revoked++;
	}
	mmap_write_unlock(view->root);
}

static bool app_invalidate(struct mmu_interval_notifier *mn,
			   const struct mmu_notifier_range *range, unsigned long seq)
{
	struct gflux_app_view *view = container_of(mn, struct gflux_app_view, notifier);
	unsigned long index = range->start >> PAGE_SHIFT;

	if (mmu_notifier_range_blockable(range))
		mutex_lock(&view->lock);
	else if (!mutex_trylock(&view->lock))
		return false;
	if (!mmu_notifier_range_blockable(range) &&
	    xa_find(&view->pins, &index, (range->end - 1) >> PAGE_SHIFT, XA_PRESENT)) {
		mutex_unlock(&view->lock);
		return false;
	}
	mmu_interval_set_seq(mn, seq);
	revoke_locked(view, range->start, range->end);
	mutex_unlock(&view->lock);
	return true;
}

static const struct mmu_interval_notifier_ops app_notifier_ops = {
	.invalidate = app_invalidate,
};

void gflux_app_revoke_locked(struct mm_struct *mm, unsigned long start, unsigned long end)
{
	struct gflux_app_view *view;

	lockdep_assert_held(gflux_alias_mm_lock(mm));
	view = xa_load(&app_views, (unsigned long)mm);
	if (!view)
		return;
	mutex_lock(&view->lock);
	revoke_locked(view, start, end);
	mutex_unlock(&view->lock);
}

/* Guest permission changes and the fork gate can precede trusted PTE edits. */
void gflux_app_limit_locked(struct mm_struct *mm, unsigned long addr,
			   bool executable, bool writable)
{
	struct gflux_app_view *view;

	lockdep_assert_held(gflux_alias_mm_lock(mm));
	view = xa_load(&app_views, (unsigned long)mm);
	if (view && ((!executable && xa_get_mark(&view->pins, addr >> PAGE_SHIFT, XA_MARK_0)) ||
		     (!writable && xa_get_mark(&view->pins, addr >> PAGE_SHIFT, XA_MARK_1))))
		gflux_app_revoke_locked(mm, addr, addr + PAGE_SIZE);
}

int gflux_app_bind(struct gflux_proc *proc)
{
	struct gflux_app_view *view;
	int err = 0;

	if (!proc->app_mm || smp_load_acquire(&proc->app_view))
		return 0;
	if (!proc->mm)
		return -ENOENT;
	if (!gflux_install_special_mapping)
		return -EOPNOTSUPP;
	mutex_lock(&proc->app_lock);
	if (proc->app_view)
		goto out;
	view = kzalloc(sizeof(*view), GFP_KERNEL);
	if (!view) {
		err = -ENOMEM;
		goto out;
	}
	view->root = proc->app_mm;
	view->key = proc->key;
	mutex_init(&view->lock);
	xa_init(&view->pins);
	err = mmu_interval_notifier_insert(&view->notifier, proc->mm, 0,
					   TASK_SIZE_MAX, &app_notifier_ops);
	if (!err) {
		mutex_lock(gflux_alias_mm_lock(proc->mm));
		err = xa_insert(&app_views, (unsigned long)proc->mm, view, GFP_KERNEL);
		mutex_unlock(gflux_alias_mm_lock(proc->mm));
		if (err)
			mmu_interval_notifier_remove(&view->notifier);
	}
	if (err)
		kfree(view);
	else
		smp_store_release(&proc->app_view, view);
out:
	mutex_unlock(&proc->app_lock);
	return err;
}

void gflux_app_unbind(struct gflux_proc *proc)
{
	struct gflux_app_view *view = proc->app_view;
	unsigned long invalidated;

	if (!view)
		return;
	mutex_lock(gflux_alias_mm_lock(proc->mm));
	xa_erase(&app_views, (unsigned long)proc->mm);
	mutex_unlock(gflux_alias_mm_lock(proc->mm));
	mmu_interval_notifier_remove(&view->notifier);
	mutex_lock(&view->lock);
	invalidated = view->revoked;
	revoke_locked(view, 0, ULONG_MAX);
	mutex_unlock(&view->lock);
	pr_debug("app projection: key=%d published=%lu invalidated=%lu teardown=%lu rx=%lu\n",
		 proc->key, view->published, invalidated, view->revoked - invalidated,
		 view->executable_publications);
	xa_destroy(&view->pins);
	kfree(view);
}

/* Begin before GUP or any source mmap/alias lock. The bound host thread owns
 * the process-slot reference through this ioctl.
 */
struct gflux_app_view *gflux_app_read_begin(struct gflux_mm_ctx *ctx, unsigned long start,
					  unsigned long end, unsigned long *seq)
{
	struct gflux_host_thread_mm *host_thread = xa_load(&ctx->host_threads, (unsigned long)task_pid(current));
	struct gflux_app_view *view;

	if (!host_thread || !host_thread->active || host_thread->active->mm != current->mm)
		return NULL;
	view = smp_load_acquire(&host_thread->active->app_view);
	if (!view || !smp_load_acquire(&ctx->base_maps_ready) ||
	    gflux_mm_range_list_overlaps(&ctx->base_maps, start, end))
		return NULL;
	*seq = mmu_interval_read_begin(&view->notifier);
	return view;
}

static bool app_leaf_matches(struct vm_area_struct *vma, unsigned long addr,
			     unsigned long pfn, bool executable, bool writable)
{
	struct gflux_follow_pfnmap_args leaf = { .vma = vma, .address = addr };
	bool matches;

	if (gflux_follow_pfnmap_start(&leaf))
		return false;
	matches = leaf.pfn == pfn && leaf.writable == writable &&
		  !!pte_exec(__pte(pgprot_val(leaf.pgprot))) == executable;
	gflux_follow_pfnmap_end(&leaf);
	return matches;
}

int gflux_app_project(struct gflux_app_view *view, unsigned long seq,
		     struct vm_area_struct *trusted, unsigned long addr,
		     struct gflux_alias_source *source, bool executable, bool writable)
{
	struct vm_area_struct *vma;
	struct gflux_alias_source *old;
	unsigned long index = addr >> PAGE_SHIFT;
	int err = 0;

	if (!view || addr < PAGE_SIZE || addr >= GFLUX_PHYS_BASE ||
	    (addr >= GFLUX_RODATA_ADDR && addr < GFLUX_RUNTIME_END) ||
	    gflux_kernel_alias(addr) || !gflux_alias_reservation_vma(trusted))
		return 0;

	mutex_lock(&view->lock);
	if (mmu_interval_read_retry(&view->notifier, seq)) {
		/* The caller must sample a new interval outside the trusted locks. */
		pr_debug("app leaf retry: va=%#lx key=%d\n", addr, view->key);
		err = -EAGAIN;
		goto out;
	}
	old = xa_load(&view->pins, index);
	/* The marks reflect the hardware permissions verified at installation. */
	if (old == source && xa_get_mark(&view->pins, index, XA_MARK_0) == executable &&
	    xa_get_mark(&view->pins, index, XA_MARK_1) == writable)
		goto out;
	if (old)
		revoke_locked(view, addr, addr + PAGE_SIZE);

	mmap_write_lock_nested(view->root, SINGLE_DEPTH_NESTING);
	vma = vma_lookup(view->root, addr);
	if (!vma) {
		/* The first PMD also contains the fixed runtime return area. */
		unsigned long size = addr < PMD_SIZE ? PAGE_SIZE : PMD_SIZE;

		vma = gflux_install_special_mapping(view->root, round_down(addr, size), size,
				      VM_PFNMAP | VM_DONTCOPY | VM_DONTDUMP, &app_mapping);
		if (IS_ERR(vma)) {
			err = PTR_ERR(vma);
			goto out_mmap;
		}
	}
	err = xa_insert(&view->pins, index, source, GFP_KERNEL);
	if (err)
		goto out_mmap;
	refcount_inc(&source->refs);
	if (vmf_insert_pfn_prot(vma, addr, page_to_pfn(source->page),
				 gflux_arch_alias_prot(writable, executable)) & VM_FAULT_ERROR ||
	    !app_leaf_matches(vma, addr, page_to_pfn(source->page), executable, writable)) {
		gflux_compat_zap_vma_ptes(vma, addr, PAGE_SIZE);
		xa_erase(&view->pins, index);
		gflux_alias_source_put(source);
		err = -EFAULT;
	} else {
		if (executable) {
			xa_set_mark(&view->pins, index, XA_MARK_0);
			view->executable_publications++;
		}
		if (writable) {
			xa_set_mark(&view->pins, index, XA_MARK_1);
			WRITE_ONCE(source->written, true);
		}
		view->published++;
		pr_debug("app leaf published: va=%#lx exec=%u write=%u key=%d\n", addr, executable, writable, view->key);
	}
out_mmap:
	mmap_write_unlock(view->root);
out:
	mutex_unlock(&view->lock);
	return err;
}
