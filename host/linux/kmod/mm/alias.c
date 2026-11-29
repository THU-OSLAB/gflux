/* Linux alias PTEs for gflux mappings and the fork write-protection gate. */

#define pr_fmt(fmt) "gflux_mm: " fmt

#include "alias.h"

/*
 * Alias VMAs use SPECIAL PFNMAP PTEs that reference the gflux page
 * direct-map PFN. The mapping is not a normal host rmap. Context-wide source
 * objects hold long-term pins; each target alias owns a source reference.
 */
/*
 * The host mm is the PTE/reservation serialization domain, including across
 * gflux contexts. Fixed buckets avoid a dynamically allocated lock lifetime.
 * Different host mms can run their expensive mmap/PTE work concurrently.
 */
struct mutex gflux_alias_locks[GFLUX_ALIAS_LOCK_COUNT];
static atomic_t gflux_alias_gate_active = ATOMIC_INIT(0);

void __init gflux_alias_locks_init(void)
{
	unsigned int bucket;

	for (bucket = 0; bucket < GFLUX_ALIAS_LOCK_COUNT; bucket++)
		mutex_init(&gflux_alias_locks[bucket]);
}

/*
 * Source pins belong to the context's physical backing domain, independently
 * of any execution mm. Target xarray entries hold references directly; each
 * new projection resolves its source before sharing an existing page pin.
 */
struct gflux_alias_mm *
gflux_alias_mm_find_locked(struct gflux_mm_ctx *ctx, struct mm_struct *mm)
{
	struct gflux_alias_mm *alias_mm;

	lockdep_assert_held(gflux_alias_mm_lock(mm));
	list_for_each_entry(alias_mm, &ctx->alias_mms[gflux_alias_bucket(mm)], node) {
		if (alias_mm->mm == mm)
			return alias_mm;
	}
	return NULL;
}

struct gflux_alias_mm *
gflux_alias_mm_get_locked(struct gflux_mm_ctx *ctx, struct mm_struct *mm,
			     gfp_t gfp)
{
	struct gflux_alias_mm *alias_mm;

	alias_mm = gflux_alias_mm_find_locked(ctx, mm);
	if (alias_mm)
		return alias_mm;
	alias_mm = kzalloc(sizeof(*alias_mm), gfp);
	if (!alias_mm)
		return NULL;
	alias_mm->mm = mm;
	xa_init(&alias_mm->aliases);
	list_add_tail(&alias_mm->node, &ctx->alias_mms[gflux_alias_bucket(mm)]);
	return alias_mm;
}

/*
 * Consume a newly acquired pin. Resolve each new request before this lookup:
 * the registry deduplicates held page identities, never cached source VAs.
 */
struct gflux_alias_source *
gflux_alias_source_take(struct gflux_mm_ctx *ctx,
		       struct page *page, gfp_t gfp)
{
	unsigned long index = page_to_pfn(page);
	XA_STATE(xas, &ctx->alias_sources, index);
	struct gflux_alias_source *source, *fresh;
	int ret;

	/* Existing pins need only the short registry/refcount critical section. */
	xa_lock(&ctx->alias_sources);
	source = xa_load(&ctx->alias_sources, index);
	if (source)
		refcount_inc(&source->refs);
	xa_unlock(&ctx->alias_sources);
	if (source) {
		unpin_user_page(page);
		return source;
	}

	fresh = kmalloc(sizeof(*fresh), gfp);
	if (!fresh) {
		unpin_user_page(page);
		return ERR_PTR(-ENOMEM);
	}
	fresh->written = false;
	fresh->page = page;
	fresh->registry = &ctx->alias_sources;
	refcount_set(&fresh->refs, 1);
	/* Allocate XArray nodes outside its spinlock; NOWAIT keeps its GFP mask. */
	do {
		xas_lock(&xas);
		source = xas_load(&xas);
		if (source) {
			refcount_inc(&source->refs);
		} else {
			xas_store(&xas, fresh);
			if (!xas_error(&xas))
				source = fresh;
		}
		xas_unlock(&xas);
	} while (xas_nomem(&xas, gfp));
	ret = xas_error(&xas);
	if (ret || source != fresh) {
		unpin_user_page(page);
		kfree(fresh);
	}
	return ret ? ERR_PTR(ret) : source;
}

void gflux_alias_source_put(struct gflux_alias_source *source)
{
	struct xarray *registry;
	bool last;

	if (!source)
		return;
	registry = source->registry;
	/* Keep zero-ref removal atomic with lookup; unpin/free outside the lock. */
	xa_lock(registry);
	last = refcount_dec_and_test(&source->refs);
	if (last)
		__xa_erase(registry, page_to_pfn(source->page));
	xa_unlock(registry);
	if (last) {
		unpin_user_pages_dirty_lock(&source->page, 1, READ_ONCE(source->written));
		kfree(source);
	}
}

/* Consume one source reference; preserve the displaced reference for rollback. */
int gflux_alias_track_source_locked(struct gflux_mm_ctx *ctx,
					 struct mm_struct *mm,
					 unsigned long addr,
					 struct gflux_alias_source *source,
					 gfp_t gfp,
					 struct gflux_alias_source **old_source)
{
	struct gflux_alias_mm *alias_mm = gflux_alias_mm_get_locked(ctx, mm, gfp);
	void *old;

	if (!alias_mm || alias_mm->released) {
		gflux_alias_source_put(source);
		return alias_mm ? -ENOENT : -ENOMEM;
	}
	old = xa_store(&alias_mm->aliases, addr >> PAGE_SHIFT, source, gfp);
	if (xa_is_err(old)) {
		gflux_alias_source_put(source);
		return xa_err(old);
	}
	*old_source = old;
	return 0;
}

void gflux_alias_restore_source_locked(struct gflux_mm_ctx *ctx,
					  struct mm_struct *mm,
					  unsigned long addr,
					  struct gflux_alias_source *old_source)
{
	struct gflux_alias_mm *alias_mm;
	void *replaced;

	alias_mm = gflux_alias_mm_find_locked(ctx, mm);
	if (WARN_ON_ONCE(!alias_mm))
		return;
	if (!old_source)
		replaced = xa_erase(&alias_mm->aliases, addr >> PAGE_SHIFT);
	else
		replaced = xa_store(&alias_mm->aliases, addr >> PAGE_SHIFT,
				    old_source, GFP_NOWAIT);
	if (WARN_ON_ONCE(xa_is_err(replaced)))
		return;
	gflux_alias_source_put(replaced);
}

static void gflux_alias_sources_release_range_locked(struct gflux_mm_ctx *ctx,
						 struct mm_struct *mm,
						 unsigned long start,
						 unsigned long end)
{
	struct gflux_alias_mm *alias_mm;
	unsigned long index, last;
	struct gflux_alias_source *pin;

	lockdep_assert_held(gflux_alias_mm_lock(mm));
	if (start >= end)
		return;
	alias_mm = gflux_alias_mm_find_locked(ctx, mm);
	if (!alias_mm)
		return;
	index = start >> PAGE_SHIFT;
	last = (end - 1) >> PAGE_SHIFT;
	while ((pin = xa_find(&alias_mm->aliases, &index, last, XA_PRESENT))) {
		xa_erase(&alias_mm->aliases, index);
		gflux_alias_source_put(pin);
		if (index == last)
			break;
		index++;
	}
}

static void gflux_alias_zap_range_locked(struct gflux_mm_ctx *ctx,
					 struct mm_struct *mm,
					 unsigned long start,
					 unsigned long end);

/*
 * Retire only indexed projections, coalescing adjacent targets. In particular,
 * execution-mm teardown must not zap unrelated runtime/device PFNMAP mappings.
 * Revocation erases this mm's index; the alias mutex keeps the walk stable.
 */
static void gflux_alias_retire_index_locked(struct gflux_mm_ctx *ctx,
					  struct mm_struct *mm,
					  struct xarray *aliases, bool user_only)
{
	unsigned long index = 0, first, last;

	lockdep_assert_held(gflux_alias_mm_lock(mm));
	while (xa_find(aliases, &index, ULONG_MAX >> PAGE_SHIFT, XA_PRESENT)) {
		if (user_only && gflux_kernel_alias(index << PAGE_SHIFT)) {
			index = GFLUX_VMALLOC_END >> PAGE_SHIFT;
			continue;
		}
		first = index;
		last = index;
		while (last + 1 < (ULONG_MAX >> PAGE_SHIFT) &&
		       (!user_only || !gflux_kernel_alias((last + 1) << PAGE_SHIFT)) &&
		       xa_load(aliases, last + 1))
			last++;
		gflux_alias_zap_range_locked(ctx, mm, first << PAGE_SHIFT,
					    (last + 1) << PAGE_SHIFT);
		index = last + 1;
	}
}

static void gflux_alias_mm_release_locked(struct gflux_mm_ctx *ctx,
					struct mm_struct *mm)
{
	struct gflux_alias_mm *alias_mm;

	lockdep_assert_held(gflux_alias_mm_lock(mm));
	alias_mm = gflux_alias_mm_find_locked(ctx, mm);
	if (!alias_mm)
		return;
	gflux_projection_mm_release(alias_mm);
	gflux_alias_retire_index_locked(ctx, mm, &alias_mm->aliases, false);
	alias_mm->released = true;
	/* A child construction can still own a gate on this execution mm. */
	if (alias_mm->gate_refs)
		return;
	list_del(&alias_mm->node);
	xa_destroy(&alias_mm->aliases);
	kfree(alias_mm);
}

void gflux_alias_release_mm(struct gflux_mm_ctx *ctx, struct mm_struct *mm)
{
	mutex_lock(gflux_alias_mm_lock(mm));
	gflux_alias_mm_release_locked(ctx, mm);
	mutex_unlock(gflux_alias_mm_lock(mm));
}

int gflux_alias_munmap_range(struct gflux_mm_ctx *ctx, unsigned long start,
			    size_t len)
{
	struct mm_struct *mm = current->mm;
	unsigned long end;
	int ret;

	if (!mm || !len || start > ULONG_MAX - len)
		return -EINVAL;
	end = start + len;
	mutex_lock(gflux_alias_mm_lock(mm));
	ret = vm_munmap(start, len);
	if (!ret)
		gflux_alias_sources_release_range_locked(ctx, mm, start, end);
	mutex_unlock(gflux_alias_mm_lock(mm));
	return ret;
}

static int gflux_alias_gate_count_get(char *buffer, const struct kernel_param *kp)
{
	return scnprintf(buffer, PAGE_SIZE, "%d", atomic_read(&gflux_alias_gate_active));
}

static const struct kernel_param_ops gflux_alias_gate_count_ops = {
	.get = gflux_alias_gate_count_get,
};
module_param_cb(fork_alias_gate_active, &gflux_alias_gate_count_ops, NULL, 0444);

/*
 * Validate every alias before releasing the exact mmap/alias lock domain which
 * installed it.  NOWAIT compares against the original request so a transient
 * gate-downgraded alias cannot complete a writable fault.  The caller passes
 * the effective writable state for blocking operations. Permission helpers
 * can return bit masks, so normalize them before bool comparison.
 */
static int
gflux_alias_verify_postcondition_locked(struct vm_area_struct *vma,
				       unsigned long uva, unsigned long pfn,
				       bool requested_writable,
				       bool executable)
{
	struct gflux_follow_pfnmap_args follow = {
		.vma = vma,
		.address = uva,
	};
	pte_t host_pte;
	int ret;

	ret = gflux_follow_pfnmap_start(&follow);
	if (ret)
		return -EAGAIN;

	host_pte = ptep_get(follow.ptep);
	ret = pte_present(host_pte) && pte_special(host_pte) &&
	      pte_pfn(host_pte) == pfn &&
	      !!pte_write(host_pte) == requested_writable &&
	      !!pte_exec(host_pte) == executable ? 0 : -EAGAIN;
	gflux_follow_pfnmap_end(&follow);
	return ret;
}

/*
 * A kernel-vmalloc fault reads the gflux PTE before entering this module.  A
 * concurrent pte_clear() can publish non-present and finish its cross-mm zap
 * before the delayed fault acquires the alias mutex.  Validate after install,
 * in the same lock domain, so that stale request cannot resurrect the old PFN.
 */
static int
gflux_alias_verify_pte_locked(struct mm_struct *mm,
			     const struct gflux_alias_args *a)
{
	__u64 current_pte;

	lockdep_assert_held(gflux_alias_mm_lock(mm));
	if (!(a->flags & GFLUX_ALIAS_F_CHECK_PTE))
		return 0;
	if (copy_from_user_nofault(
			&current_pte,
			(const void __user *)(unsigned long)a->expected_pte_addr,
			sizeof(current_pte)))
		return -EAGAIN;
	return ((current_pte ^ a->expected_pte) & a->expected_pte_mask) ?
		-EAGAIN : 0;
}

static bool gflux_alias_app_readable(const struct gflux_alias_args *a)
{
	const unsigned int required = PROT_READ | GFLUX_ALIAS_PROT_APP_READ;

	return (a->prot & required) == required;
}

/*
 * Install/verify one host projection with source ownership already held by
 * the caller.  No reservation, GUP or source bookkeeping belongs here.
 * The caller owns both locks and decides how to retire/restore source refs.
 * This is not a nonblocking interface: insertion may allocate page tables.
 */
int gflux_alias_install_pfn_locked(struct gflux_mm_ctx *ctx,
					struct vm_area_struct *vma,
					unsigned long uva, unsigned long pfn,
					const struct gflux_alias_args *a,
					bool *alias_absent, bool *app_writable)
{
	struct gflux_follow_pfnmap_args follow = {
		.vma = vma,
		.address = uva,
	};
	struct mm_struct *mm = vma->vm_mm;
	struct gflux_alias_mm *alias_mm = gflux_alias_mm_find_locked(ctx, mm);
	bool shared = a->flags & GFLUX_ALIAS_F_SHARED;
	bool nowait = a->flags & GFLUX_ALIAS_F_NOWAIT;
	bool writable = (a->prot & PROT_WRITE) &&
		(shared || !alias_mm || !alias_mm->gate_refs ||
		 gflux_kernel_alias(uva));
	bool executable = a->prot & PROT_EXEC;
	bool allow_write = writable && (a->prot & GFLUX_ALIAS_PROT_APP_WRITE) &&
			   !(a->prot & GFLUX_ALIAS_PROT_APP_EXEC);
	bool required_writable = nowait ? !!(a->prot & PROT_WRITE) : writable;
	bool alias_present = false;
	bool alias_matches = false;
	pgprot_t prot;
	vm_fault_t vmf;
	int ret;

	lockdep_assert_held(gflux_alias_mm_lock(mm));
	mmap_assert_write_locked(mm);
	if (WARN_ON_ONCE(!alias_mm))
		return -EFAULT;
	prot = gflux_arch_alias_prot(writable, executable);

	/* The fork gate and the guest may revoke access independently. */
	if (!gflux_alias_app_readable(a))
		gflux_app_revoke_locked(mm, uva, uva + PAGE_SIZE);
	else
		gflux_app_limit_locked(mm, uva, a->prot & GFLUX_ALIAS_PROT_APP_EXEC,
				      allow_write);
	/* Reservation construction owns VMA flags, never the PTE installer. */
	if (!(vma->vm_flags & VM_PFNMAP))
		return -EAGAIN;
	if (!gflux_follow_pfnmap_start(&follow)) {
		alias_present = true;
		alias_matches = follow.pfn == pfn &&
			follow.writable == writable &&
			!!pte_exec(__pte(pgprot_val(follow.pgprot))) ==
				executable;
		gflux_follow_pfnmap_end(&follow);
	}
	/* Only replacement needs revocation. Empty PFNMAP slots, including
	 * a child's first fault, have no PTE/TLB state to discard. The caller
	 * retains the old source pin across replacement and validation.
	 */
	if (!alias_matches) {
		if (alias_present)
			gflux_compat_zap_vma_ptes(vma, uva, PAGE_SIZE);
		*alias_absent = true;
		vmf = vmf_insert_pfn_prot(vma, uva, pfn, prot);
		if (vmf & VM_FAULT_ERROR) {
			pr_warn_ratelimited(
				"alias insert pid=%d uva=%#lx pfn=%#lx vmf=%#x failed\n",
				task_pid_nr(current), uva, pfn, vmf);
			return -EFAULT;
		}
	}
	/* Both identical and newly installed PTEs have the same contract. */
	ret = gflux_alias_verify_postcondition_locked(
		vma, uva, pfn, required_writable, executable);
	if (!ret)
		ret = gflux_alias_verify_pte_locked(mm, a);
	if (ret) {
		gflux_compat_zap_vma_ptes(vma, uva, PAGE_SIZE);
		*alias_absent = true;
		return ret;
	}
	/* XArray marks are a sparse bitmap of private writable projections. */
	if (writable && !shared && !gflux_kernel_alias(uva))
		xa_set_mark(&alias_mm->aliases, uva >> PAGE_SHIFT, XA_MARK_0);
	else
		xa_clear_mark(&alias_mm->aliases, uva >> PAGE_SHIFT, XA_MARK_0);
	*alias_absent = false;
	if (app_writable)
		*app_writable = allow_write;
	return 0;
}

#define GFLUX_ALIAS_SOURCE_BATCH 32

/*
 * Return a positive pinned prefix or an error. Consume short blocking GUP
 * results before preparing the next prefix. NOWAIT stays single-page and
 * never uses the blocking fast-GUP fallback.
 */
static long gflux_alias_pin_source_pages(struct mm_struct *mm,
				       unsigned long addr, unsigned int nr,
				       bool write_pin, bool nowait,
				       struct page **pages)
{
	unsigned int gup_flags =
		FOLL_LONGTERM | (write_pin ? FOLL_WRITE : 0);
	int locked = 1;
	long pinned;

	if (!nowait) {
		pinned = pin_user_pages_fast(addr, nr, gup_flags, pages);
		return pinned > 0 ? pinned : -EFAULT;
	}
	if (WARN_ON_ONCE(nr != 1))
		return -EINVAL;
	if (!mmap_read_trylock(mm))
		return -EAGAIN;
	pinned = pin_user_pages_remote(mm, addr, 1,
				       gup_flags | FOLL_NOWAIT, pages, &locked);
	if (locked)
		mmap_read_unlock(mm);
	return pinned == 1 ? 1 : (pinned < 0 ? pinned : -EAGAIN);
}

static int gflux_alias_pages_impl(struct gflux_mm_ctx *ctx, unsigned long arg)
{
	struct gflux_app_view *view;
	unsigned long seq = 0;
	struct gflux_alias_args a;
	struct mm_struct *mm = current->mm;
	struct gflux_alias_source *old_source = NULL;
	struct gflux_alias_source *source;
	struct page *source_pages[GFLUX_ALIAS_SOURCE_BATCH];
	struct gflux_alias_source *repeat_source = NULL;
	bool repeat, write_pin;
	unsigned int pinned = 0, cursor = 0;
	unsigned long source_uva = 0;
	bool source_tracked = false;
	bool nowait;
	bool alias_absent = false;
	bool mmap_locked = false;
	unsigned long i;
	int ret;

	if (!mm)
		return -EINVAL;
	if (copy_from_user(&a, (void __user *)arg, sizeof(a)))
		return -EFAULT;
	repeat = a.flags & GFLUX_ALIAS_F_REPEAT_SOURCE;
	if (!a.nr || a.nr > (1UL << 20) ||
	    a.user_va > ULONG_MAX - a.nr * PAGE_SIZE ||
	    a.src_va > ULONG_MAX - (repeat ? 1 : a.nr) * PAGE_SIZE ||
	    (a.flags & ~(GFLUX_ALIAS_F_SHARED | GFLUX_ALIAS_F_NOWAIT |
			 GFLUX_ALIAS_F_CHECK_PTE | GFLUX_ALIAS_F_REPEAT_SOURCE)) || a.pad)
		return -EINVAL;
	if (a.flags & GFLUX_ALIAS_F_CHECK_PTE) {
		if (a.nr != 1 || !a.expected_pte_addr || !a.expected_pte_mask ||
		    (a.expected_pte_addr & (sizeof(__u64) - 1)))
			return -EINVAL;
	} else if (a.expected_pte_addr || a.expected_pte ||
		   a.expected_pte_mask) {
		return -EINVAL;
	}
	write_pin = !(a.flags & GFLUX_ALIAS_F_SHARED) || (a.prot & GFLUX_ALIAS_PROT_APP_WRITE);
	nowait = a.flags & GFLUX_ALIAS_F_NOWAIT;
	view = NULL;
	if (!nowait && gflux_alias_app_readable(&a))
		view = gflux_app_read_begin(ctx, a.user_va, a.user_va + a.nr * PAGE_SIZE, &seq);
	/* Repeated-source preparation is normal-context only. */
	if (repeat && nowait)
		return -EOPNOTSUPP;
	if (repeat) {
		struct page *page;

		ret = gflux_alias_pin_source_pages(mm, a.src_va, 1,
				 write_pin, false, &page);
		if (ret > 0) {
			mutex_lock(gflux_alias_mm_lock(mm));
			repeat_source = gflux_alias_source_take(ctx, page, GFP_KERNEL);
			if (IS_ERR(repeat_source)) {
				ret = PTR_ERR(repeat_source);
				repeat_source = NULL;
			}
			mutex_unlock(gflux_alias_mm_lock(mm));
		}
		if (ret < 0)
			return ret;
	}
	for (i = 0; i < a.nr;) {
		unsigned int want = nowait ? 1 :
			min_t(unsigned long, GFLUX_ALIAS_SOURCE_BATCH, a.nr - i);

		pinned = 0;
		cursor = 0;
		source_tracked = false;
		old_source = NULL;
		alias_absent = false;
		/*
		 * GUP owns temporary pins before registry publication. Resolve the
		 * source under its host mmap/GUP locks; a host backing-page fault
		 * must not serialize every execution mm on the alias registry.
		 */
		if (repeat) {
			pinned = want;
		} else {
			ret = gflux_alias_pin_source_pages(mm, a.src_va + i * PAGE_SIZE,
						 want, write_pin,
						 nowait, source_pages);
			if (ret < 0)
				return ret;
			pinned = ret;
		}
		if (nowait) {
			if (!mutex_trylock(gflux_alias_mm_lock(mm))) {
				/* NOWAIT is single-page and cannot use repeat_source. */
				unpin_user_page(source_pages[0]);
				return -EAGAIN;
			}
		} else {
			mutex_lock(gflux_alias_mm_lock(mm));
		}

		for (cursor = 0; cursor < pinned; cursor++, i++) {
			unsigned long uva = a.user_va + i * PAGE_SIZE;
			unsigned long pfn;
			struct vm_area_struct *vma;
			bool reservation_prepared = false;
			bool app_writable;
			bool shared = a.flags & GFLUX_ALIAS_F_SHARED;
			long reserve;

			old_source = NULL;
			source_uva = uva;
			source_tracked = false;
			alias_absent = false;

			if (repeat) {
				source = repeat_source;
				refcount_inc(&source->refs);
			} else {
				source = gflux_alias_source_take(ctx,
					source_pages[cursor],
					nowait ? GFP_NOWAIT : GFP_KERNEL);
				source_pages[cursor] = NULL;
				if (IS_ERR(source)) {
					ret = PTR_ERR(source);
					goto out_unlock_alias;
				}
			}
			pfn = page_to_pfn(source->page);
			ret = gflux_alias_track_source_locked(ctx, mm, uva, source,
				nowait ? GFP_NOWAIT : GFP_KERNEL, &old_source);
			if (ret)
				goto out_unlock_alias;
			source_tracked = true;

	retry_vma:
			/* Reuse the host lock within this bounded source batch.
			 * GUP ran before the lock; reservation must drop it.
			 */
			if (!mmap_locked) {
				mmap_write_lock(mm);
				mmap_locked = true;
			}
			vma = find_vma(mm, uva);
			if ((!vma || uva < vma->vm_start ||
			     !(vma->vm_flags & VM_PFNMAP)) && !reservation_prepared) {
				unsigned long reserve_len = PAGE_SIZE;
				bool replace = true;

				/* Prepare the remaining pinned prefix in an empty hole.
				 * Never cross an existing VMA or change NOWAIT admission.
				 */
				if (!nowait && (!vma || uva < vma->vm_start)) {
					reserve_len = (unsigned long)(pinned - cursor) << PAGE_SHIFT;
					if (vma)
						reserve_len = min(reserve_len, vma->vm_start - uva);
					replace = false;
				}
				mmap_write_unlock(mm);
				mmap_locked = false;
				reserve = gflux_alias_reserve_range(uva, reserve_len, shared, replace);
				/* A concurrent mapper may have occupied the inspected hole. */
				if (!replace && reserve == -EEXIST) {
					ret = -EAGAIN;
					goto out_unlock_alias;
				}
				if (IS_ERR_VALUE(reserve) || (unsigned long)reserve != uva) {
					if (!IS_ERR_VALUE(reserve))
						vm_munmap(reserve, reserve_len);
					ret = IS_ERR_VALUE(reserve) ? (int)reserve : -EFAULT;
					pr_warn_ratelimited(
						"alias reserve pid=%d uva=%#lx failed ret=%d raw=%#lx\n",
						task_pid_nr(current), uva, ret,
						(unsigned long)reserve);
					goto out_unlock_alias;
				}
				reservation_prepared = true;
				goto retry_vma;
			}
			if (!vma || uva < vma->vm_start) {
				ret = -EFAULT;
				goto out_unlock_alias;
			}
			if ((vma->vm_flags & VM_PFNMAP) &&
			    !!(vma->vm_flags & VM_SHARED) != shared) {
				ret = -EINVAL;
				goto out_unlock_alias;
			}
			ret = gflux_alias_install_pfn_locked(ctx, vma, uva, pfn, &a,
							    &alias_absent, &app_writable);
			if (ret)
				goto out_unlock_alias;
			gflux_alias_source_put(old_source);
			old_source = NULL;
			source_tracked = false;
			/* The trusted leaf now owns its pin even if the secondary
			 * allocation fails. A retry can complete either projection.
			 */
			if (view) {
				bool exec = a.prot & GFLUX_ALIAS_PROT_APP_EXEC;

				ret = gflux_app_project(view, seq, vma, uva, source,
						       exec, app_writable);
				if (ret)
					goto out_unlock_alias;
			}
		}
		mmap_write_unlock(mm);
		mmap_locked = false;
		pinned = 0;
		mutex_unlock(gflux_alias_mm_lock(mm));
	}

	if (repeat_source) {
		mutex_lock(gflux_alias_mm_lock(mm));
		gflux_alias_source_put(repeat_source);
		mutex_unlock(gflux_alias_mm_lock(mm));
	}
	return 0;

out_unlock_alias:
	if (mmap_locked)
		mmap_write_unlock(mm);
	if (source_tracked) {
		if (alias_absent) {
			gflux_alias_restore_source_locked(ctx, mm, source_uva, NULL);
			gflux_alias_source_put(old_source);
		} else {
			gflux_alias_restore_source_locked(ctx, mm, source_uva, old_source);
		}
	}
	/* Unconsumed prepared pins still belong to this batch. */
	for (; !repeat && cursor < pinned; cursor++) {
		if (source_pages[cursor])
			unpin_user_page(source_pages[cursor]);
	}
	if (repeat_source)
		gflux_alias_source_put(repeat_source);
	mutex_unlock(gflux_alias_mm_lock(mm));
	return ret;
}

/**
 * gflux_alias_pages() - install Linux PFN aliases in current's mm
 * @ctx: owning gflux MM context
 * @arg: userspace pointer to struct gflux_alias_args
 *
 * Return: 0 on success, or a negative errno.
 */
int gflux_alias_pages(struct gflux_mm_ctx *ctx, unsigned long arg)
{
	return gflux_alias_pages_impl(ctx, arg);
}

static void gflux_alias_zap_range_locked(struct gflux_mm_ctx *ctx,
					 struct mm_struct *mm,
					 unsigned long start,
					 unsigned long end)
{
	struct vm_area_struct *vma;
	struct gflux_alias_mm *alias_mm;
	unsigned long index = start >> PAGE_SHIFT;

	lockdep_assert_held(gflux_alias_mm_lock(mm));
	if (start >= end)
		return;
	/* Every installed projection owns an indexed source under this lock. */
	alias_mm = gflux_alias_mm_find_locked(ctx, mm);
	/* Even an empty alias index must synchronize software table walkers. */
	if (alias_mm)
		gflux_projection_invalidate_locked(alias_mm, start, end);
	if (!alias_mm || !xa_find(&alias_mm->aliases, &index,
				 (end - 1) >> PAGE_SHIFT, XA_PRESENT))
		return;
	mmap_write_lock(mm);
	vma = find_vma(mm, start);
	while (vma && vma->vm_start < end) {
		unsigned long first = max(start, vma->vm_start);
		unsigned long last = min(end, vma->vm_end);

		if ((vma->vm_flags & VM_PFNMAP) && first < last)
			gflux_compat_zap_vma_ptes(vma, first, last - first);
		vma = find_vma(mm, vma->vm_end);
	}
	mmap_write_unlock(mm);
	gflux_alias_sources_release_range_locked(ctx, mm, start, end);
}

/**
 * gflux_unalias_pages() - remove stale aliases from a gflux process slot
 * @ctx: MM context containing the target process slot
 * @arg: userspace pointer to struct gflux_unalias_args
 *
 * gflux page-table updates can be performed by a guest kernel task while another
 * gflux mm is inactive (KSM is the important example).  Its hardware-visible
 * host alias then still points at the old PFN and will not fault, so the gflux
 * never gets a chance to rebuild it.  Zap only the requested special aliases
 * in that mm; the normal synchronous-fault path recreates them from the new
 * gflux PTE when the task next accesses the page.
 *
 * Return: 0 on success, or a negative errno.
 */
int gflux_unalias_pages(struct gflux_mm_ctx *ctx, unsigned long arg)
{
	struct gflux_unalias_args a;
	struct mm_struct *mm;
	struct gflux_proc *proc;
	unsigned long start, end;

	if (copy_from_user(&a, (void __user *)arg, sizeof(a)))
		return -EFAULT;
	if (!a.nr || a.nr > (1UL << 20) ||
	    a.user_va > ULONG_MAX - a.nr * PAGE_SIZE)
		return -EINVAL;

	start = a.user_va & PAGE_MASK;
	end = start + a.nr * PAGE_SIZE;
	proc = gflux_proc_get_by_key(ctx, a.proc_key);
	if (!proc)
		return -ENOENT;
	mm = READ_ONCE(proc->mm);
	if (!mm) {
		gflux_proc_put(ctx, a.proc_key, proc);
		return -ENOENT;
	}

	mutex_lock(gflux_alias_mm_lock(mm));
	gflux_alias_zap_range_locked(ctx, mm, start, end);
	mutex_unlock(gflux_alias_mm_lock(mm));
	gflux_proc_put(ctx, a.proc_key, proc);
	return 0;
}

/*
 * The last guest mm user revokes application projections before freeing its
 * PTEs and pages. Use the ownership index once, instead of issuing a host
 * ioctl and mmap lock acquisition for every (usually untouched) guest VMA.
 * Kernel-vmalloc aliases can still serve the exiting task and remain until
 * the host process slot is released or a normal kernel invalidation occurs.
 */
static int gflux_retire_user_mm(struct gflux_mm_ctx *ctx, int proc_key, bool exiting)
{
	struct gflux_alias_mm *alias_mm;
	struct gflux_proc *proc;
	struct mm_struct *mm;
	int ret = 0;

	if (proc_key <= 0)
		return -EINVAL;
	proc = gflux_proc_get_by_key(ctx, proc_key);
	if (!proc)
		return -ENOENT;
	mm = READ_ONCE(proc->mm);
	if (!mm) {
		ret = -ENOENT;
		goto out_put;
	}
	mutex_lock(gflux_alias_mm_lock(mm));
	alias_mm = gflux_alias_mm_find_locked(ctx, mm);
	if (alias_mm) {
		if (exiting)
			gflux_projection_mm_release(alias_mm);
		else
			gflux_projection_invalidate_locked(alias_mm, 0, ULONG_MAX);
		gflux_alias_retire_index_locked(ctx, mm, &alias_mm->aliases, true);
	}
	mutex_unlock(gflux_alias_mm_lock(mm));
out_put:
	gflux_proc_put(ctx, proc_key, proc);
	return ret;
}

int gflux_unalias_user_mm(struct gflux_mm_ctx *ctx, int proc_key)
{
	return gflux_retire_user_mm(ctx, proc_key, true);
}

int gflux_flush_user_mm(struct gflux_mm_ctx *ctx, int proc_key)
{
	return gflux_retire_user_mm(ctx, proc_key, false);
}

/**
 * gflux_unalias_kernel_pages() - invalidate a gflux kernel alias in every host mm
 * @ctx: MM context containing every host mm with pinned aliases
 * @arg: userspace pointer to struct gflux_kernel_unalias_args
 *
 * A gflux vmalloc PTE is shared by all gflux mms, but each SKAS host mm owns
 * an independent PFNMAP alias.  Once gflux publishes a non-present PTE,
 * zap the corresponding host alias everywhere before the backing page can be
 * reused. Participating mm state remains registered until explicit teardown.
 *
 * Return: 0 on success, or a negative errno.
 */
int gflux_unalias_kernel_pages(struct gflux_mm_ctx *ctx, unsigned long arg)
{
	struct gflux_kernel_unalias_args a;
	struct gflux_alias_mm *alias_mm;
	unsigned long start, end;

	if (copy_from_user(&a, (void __user *)arg, sizeof(a)))
		return -EFAULT;
	if (!a.nr || a.nr > (1UL << 20) ||
	    (a.user_va & ~PAGE_MASK) ||
	    a.user_va > ULONG_MAX - a.nr * PAGE_SIZE)
		return -EINVAL;

	start = a.user_va;
	end = start + a.nr * PAGE_SIZE;
	if (start < GFLUX_VMALLOC_START ||
	    end > GFLUX_VMALLOC_END)
		return -EINVAL;

	/*
	 * The gflux PTE was cleared before this call. A new installer behind an
	 * already-visited bucket must fail its expected-PTE validation, under
	 * that same bucket lock. Do not hold two buckets at the same time.
	 */
	for (unsigned int bucket = 0; bucket < GFLUX_ALIAS_LOCK_COUNT; bucket++) {
		mutex_lock(&gflux_alias_locks[bucket]);
		list_for_each_entry(alias_mm, &ctx->alias_mms[bucket], node)
			gflux_alias_zap_range_locked(ctx, alias_mm->mm, start, end);
		mutex_unlock(&gflux_alias_locks[bucket]);
	}
	return 0;
}

/*
 * The host child has no aliases (VM_DONTCOPY). Parent private aliases must
 * become read-only before guest Linux establishes COW. The paired fork
 * completion uses this host write-protection/TLB synchronization directly;
 * unchanged parent aliases remain installed throughout the transaction.
 *
 * Alias VMAs can merge and therefore contain more than one PTE.  Protecting
 * only vm_start leaves the remaining aliases writable across fork and lets
 * the parent modify COW-shared gflux pages.
 */
static int gflux_alias_writeprotect_ptes_locked(struct gflux_alias_mm *alias_mm)
{
	struct mm_struct *mm = alias_mm->mm;
	struct vm_area_struct *vma = NULL;
	struct gflux_alias_source *source;
	unsigned long index, first = ULONG_MAX, last = 0;

	lockdep_assert_held(gflux_alias_mm_lock(mm));
	if (!xa_marked(&alias_mm->aliases, XA_MARK_0))
		return 0;
	mmap_write_lock(mm);
	/* Only projections installed writable since the last gate need a walk. */
	xa_for_each_marked(&alias_mm->aliases, index, source, XA_MARK_0) {
		unsigned long addr = index << PAGE_SHIFT;
		struct gflux_follow_pfnmap_args follow = { .address = addr };

		if (gflux_kernel_alias(addr))
			continue;
		/* Revoke before acquiring the trusted PTE spinlock. */
		gflux_app_limit_locked(mm, addr, true, false);
		if (!vma || addr >= vma->vm_end)
			vma = find_vma(mm, addr);
		if (!vma || addr < vma->vm_start ||
		    !(vma->vm_flags & VM_PFNMAP) || (vma->vm_flags & VM_SHARED))
			continue;
		follow.vma = vma;
		if (gflux_follow_pfnmap_start(&follow))
			continue;
		if (follow.writable) {
			ptep_set_wrprotect(mm, addr, follow.ptep);
			first = min(first, addr);
			last = addr + PAGE_SIZE;
		}
		gflux_follow_pfnmap_end(&follow);
		xa_clear_mark(&alias_mm->aliases, index, XA_MARK_0);
	}
	if (last)
		gflux_flush_tlb_mm_range(mm, first, last, PAGE_SHIFT, false);
	mmap_write_unlock(mm);
	return 0;
}

/*
 * Fork construction and installed projections share one execution-mm state.
 * The first gate holds mm_users until the last gate closes; slot retirement
 * revokes projections immediately but keeps this state until that close.
 */
int gflux_alias_gate_acquire_mm(struct gflux_mm_ctx *ctx, struct mm_struct *mm)
{
	struct gflux_alias_mm *alias_mm;
	bool put_mm = false;
	int ret;

	mutex_lock(gflux_alias_mm_lock(mm));
	alias_mm = gflux_alias_mm_get_locked(ctx, mm, GFP_KERNEL);
	if (!alias_mm || alias_mm->released) {
		ret = alias_mm ? -ENOENT : -ENOMEM;
		goto out_unlock;
	}
	if (!alias_mm->gate_refs++)
		mmget(mm);
	atomic_inc(&gflux_alias_gate_active);
	ret = gflux_alias_writeprotect_ptes_locked(alias_mm);
	if (ret) {
		atomic_dec(&gflux_alias_gate_active);
		put_mm = !--alias_mm->gate_refs;
	}
out_unlock:
	mutex_unlock(gflux_alias_mm_lock(mm));
	if (put_mm)
		mmput(mm);
	return ret;
}

int gflux_alias_gate_release(struct gflux_mm_ctx *ctx, struct mm_struct *mm)
{
	struct gflux_alias_mm *alias_mm;
	bool put_mm;

	mutex_lock(gflux_alias_mm_lock(mm));
	alias_mm = gflux_alias_mm_find_locked(ctx, mm);
	if (WARN_ON_ONCE(!alias_mm || !alias_mm->gate_refs)) {
		mutex_unlock(gflux_alias_mm_lock(mm));
		return -EINVAL;
	}
	/* The install honors the gate; no second walk is needed. */
	atomic_dec(&gflux_alias_gate_active);
	put_mm = !--alias_mm->gate_refs;
	if (put_mm && alias_mm->released)
		gflux_alias_mm_release_locked(ctx, mm);
	mutex_unlock(gflux_alias_mm_lock(mm));
	if (put_mm)
		mmput(mm);
	return 0;
}

/**
 * gflux_fork_alias_begin() - complete a prepared fork's host address space
 * @ctx: MM context containing the prepared process slot
 * @proc_key: nonzero key returned by gflux_copy_mm()
 *
 * The parent alias gate already covers guest COW. Delay this expensive host
 * copy until guest dup_mmap has accepted every VMA and copied its PTEs. Host
 * alias reservations are VM_DONTCOPY, so the clone contains infrastructure
 * only; application aliases are rebuilt from the child's guest page tables.
 *
 * Return: 0 after publishing the host mm, or a negative errno. Failure leaves
 * the prepared slot for RELEASE_MM to discard together with its alias gate.
 */
int gflux_fork_alias_begin(struct gflux_mm_ctx *ctx, int proc_key)
{
	struct mm_struct *oldmm = NULL, *mm;
	struct gflux_proc *proc;
	int ret = -EINVAL;

	if (proc_key <= 0)
		return -EINVAL;
	proc = gflux_proc_get_by_key(ctx, proc_key);
	if (!proc)
		return -ENOENT;

	xa_lock(&ctx->procs);
	if (!READ_ONCE(proc->released) && proc->for_fork &&
	    !proc->mm && proc->alias_gate_mm &&
	    atomic_read(&proc->alias_state) == GFLUX_ALIAS_STATE_PENDING) {
		atomic_set(&proc->alias_state, GFLUX_ALIAS_STATE_COPYING);
		oldmm = proc->alias_gate_mm;
		/* RELEASE_MM may claim the gate while host duplication sleeps. */
		mmget(oldmm);
	}
	xa_unlock(&ctx->procs);
	if (!oldmm)
		goto out_put;

	mm = gflux_fork_mm_get(ctx, oldmm);
	if (!mm)
		mm = gflux_dup_mm(current, oldmm);
	if (mm) {
		mmgrab(oldmm);
		proc->fork_parent = oldmm;
	}
	mmput(oldmm);
	xa_lock(&ctx->procs);
	if (READ_ONCE(proc->released) ||
	    atomic_read(&proc->alias_state) != GFLUX_ALIAS_STATE_COPYING) {
		ret = -ENOENT;
	} else if (!mm) {
		atomic_set(&proc->alias_state, GFLUX_ALIAS_STATE_PENDING);
		ret = -ENOMEM;
	} else {
		WRITE_ONCE(proc->mm, mm);
		atomic_set(&proc->alias_state, GFLUX_ALIAS_STATE_ACTIVE);
		mm = NULL; /* Transfer the clone's ownership to the slot. */
		ret = 0;
	}
	xa_unlock(&ctx->procs);
	if (mm)
		mmput(mm);
out_put:
	gflux_proc_put(ctx, proc_key, proc);
	return ret;
}

/**
 * gflux_fork_alias_end() - finish gflux fork and release its alias gate
 * @ctx: MM context containing the copied process slot
 * @proc_key: nonzero key passed to gflux_fork_alias_begin()
 *
 * Return: 0 when the active-to-none transition and gate release succeed, or
 * a negative errno.
 */
int gflux_fork_alias_end(struct gflux_mm_ctx *ctx, int proc_key)
{
	struct mm_struct *gate_mm;
	struct gflux_proc *proc;
	int old_state;
	int ret;

	if (proc_key <= 0)
		return -EINVAL;
	proc = gflux_proc_get_by_key(ctx, proc_key);
	if (!proc)
		return -ENOENT;
	/* RELEASE_MM uses this same lock to claim state and gate together. */
	xa_lock(&ctx->procs);
	old_state = atomic_cmpxchg(&proc->alias_state,
				   GFLUX_ALIAS_STATE_ACTIVE,
				   GFLUX_ALIAS_STATE_NONE);
	if (old_state != GFLUX_ALIAS_STATE_ACTIVE) {
		xa_unlock(&ctx->procs);
		gflux_proc_put(ctx, proc_key, proc);
		return -EINVAL;
	}

	gate_mm = xchg(&proc->alias_gate_mm, NULL);
	xa_unlock(&ctx->procs);
	/* Gate release and final puts may sleep; never hold xa_lock here. */
	if (WARN_ON_ONCE(!gate_mm))
		ret = -EINVAL;
	else
		ret = gflux_alias_gate_release(ctx, gate_mm);
	gflux_proc_put(ctx, proc_key, proc);
	return ret;
}
