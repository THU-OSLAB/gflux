// SPDX-License-Identifier: GPL-2.0
#define pr_fmt(fmt) "mpk_uaccess: " fmt

#include <linux/errno.h>
#include <linux/export.h>
#include <linux/overflow.h>
#include <linux/printk.h>
#include <linux/sched.h>
#include <linux/mm.h>
#include <linux/slab.h>
#include <asm/barrier.h>
#include <asm/unistd.h>
#include <asm/host_dev.h>
#include <asm/mpk_uaccess.h>
#include <asm/processor.h>
#ifdef CONFIG_GFLUX_EXECUTABLE
#include <asm/guest_mm.h>
#include <linux/srcu.h>
#include <linux/uaccess.h>
#include <asm/guest_rewrite.h>
#include <asm/exception.h>

int gflux_guest_uaccess_init(struct mm_struct *mm)
{
	struct srcu_struct *srcu = kzalloc(sizeof(*srcu), GFP_KERNEL);
	int error;

	/* The native admission hook currently covers Linux's slow GUP path. */
	BUILD_BUG_ON(IS_ENABLED(CONFIG_HAVE_FAST_GUP));
	if (!srcu)
		return -ENOMEM;
	error = init_srcu_struct(srcu);
	if (error) {
		kfree(srcu);
		return error;
	}
	mm->context.guest_uaccess = srcu;
	return 0;
}

void gflux_guest_uaccess_destroy(struct mm_struct *mm)
{
	struct srcu_struct *srcu = mm->context.guest_uaccess;

	if (!srcu)
		return;
	/* exit_mmap has no users left; init failure also has no readers.
	 * Cleanup can sleep, so it must normally precede final mmdrop.
	 */
	cleanup_srcu_struct(srcu);
	mm->context.guest_uaccess = NULL;
	kfree(srcu);
}

void gflux_guest_uaccess_drain(struct mm_struct *mm)
{
	lockdep_assert_held(&mm->context.host_rewrite_mutex);
	BUG_ON(!mm->context.guest_uaccess);
	synchronize_srcu(mm->context.guest_uaccess);
}

bool gflux_guest_uaccess_begin(const void __user *addr, unsigned long len,
			      struct gflux_uaccess_guard *guard)
{
	struct mm_struct *mm = current->mm;

	/* A publisher holds host_rewrite_mutex while draining old readers.
	 * A sleeping fault may need a userspace resolver which takes that mutex:
	 * fix up the copy first, then resolve outside the reader lifetime.
	 */
	pagefault_disable();
	guard->srcu = mm ? mm->context.guest_uaccess : NULL;
	if (guard->srcu)
		guard->index = srcu_read_lock(guard->srcu);
	/* Register before checking admission: publication then a grace period
	 * must cover a reader preempted between this check and its memory access.
	 */
	if (gflux_mpk_uaccess_range_ok(addr, len))
		return true;
	gflux_guest_uaccess_end(guard);
	return false;
}

void gflux_guest_uaccess_end(struct gflux_uaccess_guard *guard)
{
	if (guard->srcu)
		srcu_read_unlock(guard->srcu, guard->index);
	pagefault_enable();
}
EXPORT_SYMBOL(gflux_guest_uaccess_begin);
EXPORT_SYMBOL(gflux_guest_uaccess_end);

static bool guest_uaccess_resolve(void __user *user, bool write)
{
	struct mm_struct *mm = current->mm;
	struct gflux_guest_fault_transaction transaction;
	struct vm_area_struct *vma;
	unsigned long address = (unsigned long)user;
	unsigned int flags = FAULT_FLAG_ALLOW_RETRY | FAULT_FLAG_KILLABLE;
	vm_fault_t fault;
	bool resolved = false;

	if (write)
		flags |= FAULT_FLAG_WRITE;
	gflux_guest_fault_begin(&transaction, mm, address);
	for (;;) {
		if (fatal_signal_pending(current))
			break;
		/* Use the same stack growth and x86 permission policy as the direct
		 * handler. fixup_user_fault's GUP policy neither grows stacks nor
		 * permits a read from a write-only VMA, although x86 permits it.
		 */
		vma = lock_mm_and_find_vma(mm, address, NULL);
		if (!vma)
			break;
		if (!gflux_mpk_uaccess_range_ok(user, 1) ||
		    gflux_fault_access_error(write ? GFLUX_PF_WRITE : 0,
			vma->vm_flags & VM_READ, vma->vm_flags & VM_WRITE,
			vma->vm_flags & VM_EXEC)) {
			mmap_read_unlock(mm);
			break;
		}
		/* Match the MM retry protocol used by fixup_user_fault: RETRY and
		 * COMPLETED drop mmap_lock; ordinary success/errors retain it.
		 * No get_user-based prefault helper may recurse back into this path.
		 */
		fault = handle_mm_fault(vma, address, flags, NULL);
		if (!(fault & (VM_FAULT_RETRY | VM_FAULT_COMPLETED)))
			mmap_read_unlock(mm);
		if (fault & VM_FAULT_ERROR)
			break;
		if (fault & VM_FAULT_RETRY) {
			flags |= FAULT_FLAG_TRIED;
			continue;
		}
		resolved = true;
		break;
	}
	/* Reuse the direct fault path's projection tracking: a newly installed
	 * PTE needs no duplicate MM_SYNC, but an old revoked alias still does.
	 */
	if (resolved)
		resolved = !gflux_guest_fault_commit(mm, address);
	gflux_guest_fault_end(&transaction);
	return resolved;
}

unsigned long gflux_guest_uaccess_retry(void *kernel, void __user *user,
				      unsigned long len, enum gflux_uaccess_op op)
{
	struct gflux_uaccess_guard guard;
	unsigned long left, copied;

	/* Preserve nofault, IRQ-off and atomic callers' original contract. */
	if (faulthandler_disabled() || irqs_disabled() || !current->mm)
		return len;
	while (len) {
		if (fatal_signal_pending(current) ||
		    !guest_uaccess_resolve(user, op != GFLUX_UACCESS_READ))
			break;
		/* Recheck admission after every sleeping resolution. */
		if (!gflux_guest_uaccess_begin(user, len, &guard))
			break;
		/* An initial scalar access can straddle a page boundary. Resolving
		 * its first page may leave the second absent; bytewise REP then
		 * supplies an exact residual for the next resolution, even when the
		 * original scalar instruction could not report partial progress.
		 */
		if (op == GFLUX_UACCESS_CLEAR)
			left = gflux_clear_user_generic(user, len);
		else if (op == GFLUX_UACCESS_WRITE)
			left = copy_user_generic((__force void *)user, kernel, len);
		else
			left = copy_user_generic(kernel, (__force void *)user, len);
		gflux_guest_uaccess_end(&guard);
		copied = len - left;
		user += copied;
		if (kernel)
			kernel += copied;
		len = left;
	}
	return len;
}
EXPORT_SYMBOL(gflux_guest_uaccess_retry);

static bool guest_rewrite_copy_allowed(const void __user *address, unsigned long len)
{
	unsigned long start = (unsigned long)address;

	return gflux_guest_data_range_valid(start, len) &&
		gflux_guest_rewrite_owned_range(start, start + len);
}

/* Only these explicit backend copies bypass the published exclusion. An
 * unrelated callback running in the owner's task must use normal uaccess.
 */
unsigned long gflux_guest_rewrite_copy_from_user(void *to, const void __user *from,
						unsigned long len)
{
	if (!len)
		return 0;
	if (!guest_rewrite_copy_allowed(from, len))
		return len;
	return copy_user_generic(to, (__force void *)from, len);
}

unsigned long gflux_guest_rewrite_copy_to_user(void __user *to, const void *from,
					      unsigned long len)
{
	if (!len)
		return 0;
	if (!guest_rewrite_copy_allowed(to, len))
		return len;
	return copy_user_generic((__force void *)to, from, len);
}
#endif

#ifndef CONFIG_GFLUX_EXECUTABLE
static struct gflux_mpk_base_map *gflux_mpk_base_maps;
static unsigned int gflux_mpk_base_map_count;

static bool gflux_mpk_ranges_compact(struct gflux_mpk_base_map *maps,
				    unsigned int *nr)
{
	unsigned int i, out = 0;

	for (i = 0; i < *nr; i++) {
		if (maps[i].start >= maps[i].end)
			return false;
		if (i && maps[i - 1].start > maps[i].start)
			return false;

		if (out && maps[out - 1].end >= maps[i].start) {
			if (maps[i].end > maps[out - 1].end)
				maps[out - 1].end = maps[i].end;
			continue;
		}
		if (out != i)
			maps[out] = maps[i];
		out++;
	}
	*nr = out;
	return true;
}
#endif

#ifdef CONFIG_GFLUX_MPK
int gflux_mpk_uaccess_init(void)
{
#ifdef CONFIG_GFLUX_EXECUTABLE
	/* Boot admission already validated R0's immutable reserved-range table. */
	return 0;
#else
	struct gflux_mpk_base_map *maps;
	unsigned int nr = 0, fetched = 0;
	int ret;

	ret = gflux_host_dev_get_base_maps(NULL, 0, &nr);
	if (ret != -ENOSPC || !nr) {
		if (!ret)
			ret = -ENOENT;
		return ret;
	}

	maps = kcalloc(nr, sizeof(*maps), GFP_KERNEL);
	if (!maps)
		return -ENOMEM;

	ret = gflux_host_dev_get_base_maps(maps, nr, &fetched);
	if (ret || fetched != nr) {
		kfree(maps);
		if (!ret)
			ret = -EAGAIN;
		return ret;
	}
	if (!gflux_mpk_ranges_compact(maps, &fetched)) {
		kfree(maps);
		return -EINVAL;
	}

	WRITE_ONCE(gflux_mpk_base_maps, maps);
	smp_store_release(&gflux_mpk_base_map_count, fetched);
	pr_info("protecting %u pre-application host VMA ranges (%u raw)\n",
		fetched, nr);
	return 0;
#endif
}

void gflux_mpk_uaccess_enter(void)
{
	current->thread.mpk_uaccess_depth++;
}

void gflux_mpk_uaccess_exit(void)
{
	current->thread.mpk_uaccess_depth--;
}

unsigned int gflux_mpk_uaccess_suspend(void)
{
	unsigned int depth = current->thread.mpk_uaccess_depth;

	current->thread.mpk_uaccess_depth = 0;
	return depth;
}

void gflux_mpk_uaccess_resume(unsigned int depth)
{
	current->thread.mpk_uaccess_depth = depth;
}

void gflux_mpk_uaccess_reset(void)
{
	current->thread.mpk_uaccess_depth = 0;
}
#endif

bool gflux_mpk_uaccess_range_ok(const void __user *addr, unsigned long len)
{
#ifdef CONFIG_GFLUX_EXECUTABLE
	unsigned long start = (unsigned long)addr;

	return gflux_guest_data_range_valid(start, len) &&
		(!len || !current->mm || !gflux_rewrite_range_busy(current->mm, start, start + len));
#else
	const struct gflux_mpk_base_map *maps;
	unsigned long start = (unsigned long)addr;
	unsigned long end;
	unsigned int lo, hi, nr;

	if (!len)
		return true;
	if (start >= TASK_SIZE || len > TASK_SIZE - start ||
	    check_add_overflow(start, len, &end))
		return false;

	nr = smp_load_acquire(&gflux_mpk_base_map_count);
	maps = READ_ONCE(gflux_mpk_base_maps);

	lo = 0;
	hi = nr;
	while (lo < hi) {
		unsigned int mid = lo + (hi - lo) / 2;

		if (maps[mid].end <= start)
			lo = mid + 1;
		else
			hi = mid;
	}

	return lo == nr || maps[lo].start >= end;
#endif
}

bool gflux_mpk_uaccess_ok(const void __user *addr, unsigned long len)
{
#ifndef CONFIG_GFLUX_EXECUTABLE
	if (!current->thread.mpk_uaccess_depth)
		return true;
#endif
	return gflux_mpk_uaccess_range_ok(addr, len);
}
EXPORT_SYMBOL(gflux_mpk_uaccess_ok);
