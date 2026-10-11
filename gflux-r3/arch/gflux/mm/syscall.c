// SPDX-License-Identifier: GPL-2.0
/* Linux VMA syscalls and executable-mapping admission transactions. */
#include <linux/err.h>
#include <linux/bitmap.h>
#include <linux/mm.h>
#include <linux/mman.h>
#include <linux/mempolicy.h>
#include <linux/mutex.h>
#include <linux/overflow.h>
#include <linux/personality.h>
#include <linux/sched/mm.h>
#include <linux/syscalls.h>

#include <asm/aspace.h>
#include <asm/boot_profile.h>
#include <asm/exec_image.h>
#include <asm/mmu.h>
#include <asm/mm_probe.h>
#include <asm/uaccess_guard.h>
#include <asm/processor.h>
#include <asm/return.h>
#include <asm/rewrite.h>
#include <asm/runtime.h>
#include <asm/syscalls.h>
#include <asm/xol.h>

#include <uapi/gflux/rewrite.h>

#define GFLUX_MAP_FIXED_FLAGS (MAP_FIXED | MAP_FIXED_NOREPLACE)

SYSCALL_DEFINE5(gflux_get_mempolicy, int __user *, policy,
		unsigned long __user *, nmask, unsigned long, maxnode,
		unsigned long, addr, unsigned long, flags)
{
#ifdef CONFIG_NUMA
	/* Runtime-owned VMAs, including the syscall trampoline at zero, are
	 * not application memory-policy targets. Keep Linux's earlier nodemask
	 * and flag errors authoritative; valid application queries use Linux's
	 * normal policy lookup and copyout, including for PROT_NONE mappings.
	 */
	if ((!nmask || maxnode >= nr_node_ids) && (flags & MPOL_F_ADDR) &&
	    !(flags & ~(unsigned long)(MPOL_F_NODE | MPOL_F_ADDR)) &&
	    !gflux_data_range_valid(untagged_addr(addr), 1))
		return -EFAULT;
#endif
	return sys_get_mempolicy(policy, nmask, maxnode, addr, flags);
}

static __always_inline bool gflux_rewrite_reserved_range(unsigned long start,
						 unsigned long len)
{
	if (!len)
		return false;
	if (start < PAGE_SIZE)
		return true;
	if (start >= GFLUX_RUNTIME_RESERVED_END)
		return false;

	return start >= GFLUX_RUNTIME_HEADER_ADDR || len > GFLUX_RUNTIME_HEADER_ADDR - start;
}

static __always_inline bool gflux_wx_prot(unsigned long prot)
{
	return (prot & (PROT_WRITE | PROT_EXEC)) ==
	       (PROT_WRITE | PROT_EXEC);
}

static long gflux_invalidate_exec_range(unsigned long start,
				       unsigned long len, bool restore)
{
	if (!len)
		return 0;
	if (len > ULONG_MAX - (PAGE_SIZE - 1))
		return -EINVAL;
	return gflux_invalidate_exec((void *)start, PAGE_ALIGN(len),
					       restore);
}

static bool gflux_user_range_has_flags(unsigned long start, unsigned long len,
				       vm_flags_t flags, bool direct_exec)
{
	struct vm_area_struct *vma;
	unsigned long end;
	bool shared = false;

	if (!current->mm || !len || check_add_overflow(start, len, &end))
		return false;

	mmap_read_lock(current->mm);
	for (vma = find_vma(current->mm, start);
	     vma && vma->vm_start < end;
	     vma = find_vma(current->mm, vma->vm_end)) {
		if (vma->vm_end > start && (vma->vm_flags & flags) &&
		    (!direct_exec || !gflux_xol_required(vma->vm_flags))) {
			shared = true;
			break;
		}
	}
	mmap_read_unlock(current->mm);
	return shared;
}

static bool gflux_user_range_has_direct_exec(unsigned long start, unsigned long len)
{
	return gflux_user_range_has_flags(start, len, VM_EXEC, true);
}

/*
 * Publish the task that owns this mm's rewrite transaction. Competing uaccess
 * and GUP operations must not write through the kernel domain while aliases
 * are temporarily writable. The owner can still populate, inspect and patch
 * its own interval. Neither this seqlock nor mmap_lock spans faultable copies.
 */
static void rewrite_range_publish(unsigned long start, unsigned long end, bool drain)
{
	mm_context_t *ctx = &current->mm->context;
	unsigned long flags;

	lockdep_assert_held(&ctx->rewrite_mutex);
	/* Finish GUP walks admitted before publication before inspecting pages. */
	if (start < end)
		mmap_write_lock(current->mm);
	write_seqlock_irqsave(&ctx->rewrite_range_lock, flags);
	ctx->rewrite_start = start;
	ctx->rewrite_end = end;
	ctx->rewrite_owner = start < end ? current : NULL;
	write_sequnlock_irqrestore(&ctx->rewrite_range_lock, flags);
	if (start < end) {
		mmap_write_unlock(current->mm);
		/* Existing user copies may fault or sleep; never wait under mmap_lock. */
		if (drain)
			gflux_uaccess_drain(current->mm);
	}
}

void gflux_rewrite_range_publish(unsigned long start, unsigned long end)
{
	rewrite_range_publish(start, end, true);
}

/* Only binfmt's new mm before application execution. Its uaccess SRCU domain
 * was allocated with this mm, and no other application task can use it yet.
 * Earlier argv/string copies have finished in this task. Remote GUP walks
 * still synchronize with mmap_lock above, and the image publisher rechecks
 * its read-only source VMA before replacement. No user alias is made writable.
 */
void gflux_exec_rewrite_range_publish(unsigned long start, unsigned long end)
{
	BUG_ON(!current->in_execve || start >= end);
	rewrite_range_publish(start, end, false);
}

bool gflux_rewrite_range_busy(struct mm_struct *mm, unsigned long start,
			     unsigned long end)
{
	mm_context_t *ctx = &mm->context;
	unsigned long first, last;
	unsigned int seq;

	do {
		seq = read_seqbegin(&ctx->rewrite_range_lock);
		first = ctx->rewrite_start;
		last = ctx->rewrite_end;
	} while (read_seqretry(&ctx->rewrite_range_lock, seq));

	return start < last && end > first;
}

bool gflux_rewrite_conflicts(struct mm_struct *mm, unsigned long start,
				  unsigned long end)
{
	struct task_struct *owner;
	unsigned long first, last;
	unsigned int seq;

	if (!mm)
		return false;
	do {
		seq = read_seqbegin(&mm->context.rewrite_range_lock);
		first = mm->context.rewrite_start;
		last = mm->context.rewrite_end;
		owner = mm->context.rewrite_owner;
	} while (read_seqretry(&mm->context.rewrite_range_lock, seq));
	return start < last && end > first && (current != owner || in_interrupt());
}

bool gflux_rewrite_owned_range(unsigned long start, unsigned long end)
{
	struct mm_struct *mm = current->mm;
	mm_context_t *ctx;

	if (!mm || in_interrupt())
		return false;
	ctx = &mm->context;
	if (READ_ONCE(ctx->rewrite_owner) != current)
		return false;
	lockdep_assert_held(&ctx->rewrite_mutex);
	return start < end && start >= ctx->rewrite_start && end <= ctx->rewrite_end;
}

#ifdef CONFIG_GFLUX_MPK
static long gflux_rewrite_protect_begin(unsigned long start, unsigned long len)
{
	return gflux_aspace_rewrite_begin(current->mm, start, len);
}

static long gflux_rewrite_protect_end(unsigned long start, unsigned long len)
{
	return gflux_aspace_rewrite_end(current->mm, start, len);
}
#endif

/* Rewriting must fault pages in even when the VMA has VM_LOCKONFAULT. */
#ifndef CONFIG_GFLUX_MPK
static long gflux_populate_rewrite_range(unsigned long start, unsigned long len)
{
	unsigned long nr_pages = len >> PAGE_SHIFT;
	long ret;

	while (nr_pages) {
		/* The transaction has already granted temporary write access. */
		ret = get_user_pages_unlocked(start, nr_pages, NULL, FOLL_WRITE);
		if (ret <= 0)
			return ret ? ret : -EFAULT;
		start += ret << PAGE_SHIFT;
		nr_pages -= ret;
	}
	return 0;
}
#endif

static long gflux_protect_user_range(unsigned long start, unsigned long len,
				     unsigned long final_prot, bool initial_exec)
{
	unsigned long rewrite_len;
	unsigned int read_implies_exec;
	unsigned long rewrite_prot =
		(final_prot | PROT_READ | PROT_WRITE) & ~PROT_EXEC;
	unsigned long failure_prot = final_prot & ~(PROT_WRITE | PROT_EXEC);
	long ret;
	bool range_published = false;
	struct gflux_exec_policy policy = { };
#ifdef CONFIG_GFLUX_MPK
	bool kernel_pkey = false;
	struct gflux_rewrite_pages rewrite_pages = { };
#endif

	if (!len)
		return 0;
	if (len > ULONG_MAX - (PAGE_SIZE - 1))
		return -EINVAL;
	rewrite_len = PAGE_ALIGN(len);

	/*
	 * A range which is neither executable now nor becoming executable has no
	 * rewrite state to create or invalidate.  Keep its protection transition
	 * entirely in the LibOS mm; flush_tlb_range() revokes the old host
	 * aliases so subsequent accesses use the final Linux PTE permissions. Do not temporarily rekey
	 * ordinary data aliases to the kernel pkey: that intermediate state
	 * is visible to another userspace thread racing mprotect().
	 */
	if (!(final_prot & PROT_EXEC) &&
	    !gflux_user_range_has_direct_exec(start, len))
		return sys_mprotect(start, rewrite_len, final_prot);

	/* The validator's temporary writable mapping must remain non-executable. */
	read_implies_exec = current->personality & READ_IMPLIES_EXEC;
	current->personality &= ~READ_IMPLIES_EXEC;
	/* Check the owning VMAs inside the same transaction as rewriting. */
	if ((final_prot & PROT_EXEC) &&
	    gflux_user_range_has_flags(start, rewrite_len, VM_SHARED, false)) {
		ret = -EPERM;
		goto out_restore_personality;
	}
	if (initial_exec)
		gflux_exec_rewrite_range_publish(start, start + rewrite_len);
	else
		gflux_rewrite_range_publish(start, start + rewrite_len);
	range_published = true;
	gflux_boot_mark("exec.write.begin");
	ret = sys_mprotect(start, rewrite_len, rewrite_prot);
	gflux_boot_mark("exec.write.end");
	if (ret)
		goto out_restore_personality;
#ifdef CONFIG_GFLUX_MPK
	ret = gflux_rewrite_pin(start, rewrite_len, &rewrite_pages);
#else
	ret = gflux_populate_rewrite_range(start, rewrite_len);
#endif
	gflux_boot_mark("exec.populate.end");
	if (ret)
		goto out_failure_prot;
#ifdef CONFIG_GFLUX_MPK
	ret = gflux_rewrite_protect_begin(start, rewrite_len);
	/* FOLL_WRITE has made affected image pages private anonymous copies. */
	if (!ret)
		gflux_exec_image_restore_file(start, rewrite_len);
	kernel_pkey = !ret;
	if (ret)
		goto out_failure_prot;
#endif
	if (final_prot & PROT_EXEC)
		ret = gflux_rewrite_exec((void *)start, rewrite_len, &policy);
	else
		ret = gflux_invalidate_exec_range(start, rewrite_len, true);
	gflux_boot_mark("exec.rewrite.end");
	if (ret)
		goto out_failure_prot;
	/* Only this checked publication may install fresh directly executable
	 * PTEs. Later file refaults/userfaultfd fills must not inherit admission.
	 */
	smp_store_release(&current->mm->context.exec_publish, &policy);
	ret = sys_mprotect(start, rewrite_len, final_prot);
	gflux_boot_mark("exec.publish.end");
	smp_store_release(&current->mm->context.exec_publish, NULL);
	if (!ret)
		goto out_release_protection;

out_failure_prot:
	/* Revoke W/X before releasing the temporary kernel-only data key. */
	sys_mprotect(start, rewrite_len, failure_prot);
out_release_protection:
#ifdef CONFIG_GFLUX_MPK
	if (kernel_pkey) {
		long rekey_ret = gflux_rewrite_protect_end(start, rewrite_len);

		if (!ret)
			ret = rekey_ret;
	}
#endif
out_restore_personality:
	bitmap_free(policy.xol);
#ifdef CONFIG_GFLUX_MPK
	gflux_rewrite_unpin(&rewrite_pages);
#endif
	if (range_published)
		gflux_rewrite_range_publish(0, 0);
	current->personality |= read_implies_exec;
	return ret;
}

SYSCALL_DEFINE2(gflux_process_mrelease, int, pidfd, unsigned int, flags)
{
#ifdef CONFIG_GFLUX_MPK
	return -EPERM;
#else
	return sys_process_mrelease(pidfd, flags);
#endif
}

SYSCALL_DEFINE4(gflux_pkey_mprotect, unsigned long, start, size_t, len,
		unsigned long, prot, int, pkey)
{
	/* Protection keys belong to the gFlux runtime, not application syscalls. */
	return -ENOSYS;
}

SYSCALL_DEFINE2(gflux_pkey_alloc, unsigned long, flags,
		unsigned long, init_val)
{
	/* Protection keys belong to the gFlux runtime, not application syscalls. */
	return -ENOSYS;
}

SYSCALL_DEFINE1(gflux_pkey_free, int, pkey)
{
	/* Protection keys belong to the gFlux runtime, not application syscalls. */
	return -ENOSYS;
}

/*
 * Rewriting is the architecture operation. VMA permissions, splitting, file
 * checks and errors continue through Linux mprotect. Limit scans to the file's
 * backed pages; an executable mmap beyond EOF must retain ordinary SIGBUS.
 */
static long gflux_protect_mapping(unsigned long start, unsigned long len,
				unsigned long prot, bool initial_exec)
{
	unsigned long end, cursor;
	bool read_implies_exec = (prot & PROT_READ) &&
		(current->personality & READ_IMPLIES_EXEC);
	long ret = 0;

	if (!(prot & PROT_EXEC) && !read_implies_exec)
		return gflux_protect_user_range(start, len, prot, initial_exec);
	if (offset_in_page(start) || len > ULONG_MAX - (PAGE_SIZE - 1))
		return -EINVAL;
	len = PAGE_ALIGN(len);
	if (check_add_overflow(start, len, &end))
		return -ENOMEM;
	for (cursor = start; cursor < end;) {
		struct vm_area_struct *vma;
		unsigned long next, scan_end, final_prot = prot;

		mmap_read_lock(current->mm);
		vma = find_vma(current->mm, cursor);
		if (!vma || cursor < vma->vm_start) {
			mmap_read_unlock(current->mm);
			return -ENOMEM;
		}
		next = min(end, vma->vm_end);
		scan_end = next;
		if (read_implies_exec && (vma->vm_flags & VM_MAYEXEC))
			final_prot |= PROT_EXEC;
		if (gflux_xol_required((vma->vm_flags & ~(VM_READ | VM_WRITE | VM_EXEC)) |
				      calc_vm_prot_bits(final_prot, 0))) {
			bool restore = (vma->vm_flags & VM_EXEC) &&
				       !gflux_xol_required(vma->vm_flags);

			mmap_read_unlock(current->mm);
			/* Restore any old private RX rewrite before granting W+X. */
			if (restore) {
				ret = gflux_protect_user_range(cursor, next - cursor,
							     PROT_READ | PROT_WRITE, initial_exec);
				if (ret)
					return ret;
			}
			ret = sys_mprotect(cursor, next - cursor, final_prot);
			if (ret)
				return ret;
			cursor = next;
			continue;
		}
		if ((final_prot & PROT_EXEC) && (vma->vm_flags & VM_SHARED)) {
			mmap_read_unlock(current->mm);
			return -EPERM;
		}
		if ((final_prot & PROT_EXEC) && vma->vm_file) {
			loff_t pos = ((loff_t)vma->vm_pgoff << PAGE_SHIFT) +
				     cursor - vma->vm_start;
			loff_t size = i_size_read(file_inode(vma->vm_file));

			if (size <= pos)
				scan_end = cursor;
			else if (size - pos < next - cursor)
				scan_end = cursor + PAGE_ALIGN(size - pos);
		}
		mmap_read_unlock(current->mm);
		if (scan_end > cursor) {
			ret = gflux_protect_user_range(cursor, scan_end - cursor,
						       final_prot, initial_exec);
			if (ret)
				return ret;
		}
		if (scan_end < next) {
			ret = sys_mprotect(scan_end, next - scan_end, final_prot);
			if (ret)
				return ret;
		}
		cursor = next;
	}
	return ret;
}

static long gflux_mprotect_range(unsigned long start, size_t len,
				 unsigned long prot, bool initial_exec)
{
	long ret;
	u64 total, waiting, held;

	if (gflux_rewrite_reserved_range(start, len))
		return start < PAGE_SIZE ?
			(offset_in_page(start) ? -EINVAL : -ENOMEM) : -EPERM;
	total = gflux_mm_probe_begin();
	waiting = gflux_mm_probe_begin();
	mutex_lock(&current->mm->context.rewrite_mutex);
	held = gflux_mm_probe_begin();
	gflux_mm_probe_end(GFLUX_MM_REWRITE_WAIT, waiting);
	ret = gflux_protect_mapping(start, len, prot, initial_exec);
	gflux_mm_probe_end(GFLUX_MM_REWRITE_HELD, held);
	mutex_unlock(&current->mm->context.rewrite_mutex);
	gflux_mm_probe_end(GFLUX_MM_PROTECT, total);
	return ret;
}

SYSCALL_DEFINE3(gflux_mprotect, unsigned long, start, size_t, len,
		unsigned long, prot)
{
	return gflux_mprotect_range(start, len, prot, false);
}

/* Binfmt owns a fresh mm: argv copies have completed and no App can use it.
 * Keep normal permission checks and rewriting; there are no old copy readers
 * to drain. Ordinary mmap/mprotect still performs its SRCU grace period.
 */
long gflux_exec_mprotect(unsigned long start, size_t len, unsigned long prot)
{
	return gflux_mprotect_range(start, len, prot, true);
}

SYSCALL_DEFINE2(gflux_munmap, unsigned long, addr, size_t, len)
{
	long ret;

	if (gflux_rewrite_reserved_range(addr, len))
		return -EPERM;
	mutex_lock(&current->mm->context.rewrite_mutex);
	ret = vm_munmap(addr, len);
	if (!ret)
		ret = gflux_invalidate_exec_range(addr, len, false);
	mutex_unlock(&current->mm->context.rewrite_mutex);
	return ret;
}

SYSCALL_DEFINE5(gflux_mremap, unsigned long, addr, unsigned long, old_len,
		unsigned long, new_len, unsigned long, flags,
		unsigned long, new_addr)
{
	long ret;

	if (!PAGE_ALIGNED(addr))
		return -EINVAL;
	if (gflux_rewrite_reserved_range(addr, old_len) ||
	    ((flags & MREMAP_FIXED) &&
	     gflux_rewrite_reserved_range(new_addr, new_len)))
		return -EPERM;
	/*
	 * Linux can relocate only the VMA containing addr. A range extending
	 * into an executable neighbor is rejected by Linux's source-size check;
	 * that neighbor must not turn EFAULT into an architecture policy error.
	 * Moving the executable source itself still needs rewrite relocation.
	 */
	mutex_lock(&current->mm->context.rewrite_mutex);
	if ((flags || new_len > old_len) &&
	    gflux_user_range_has_direct_exec(addr, 1))
		ret = -EPERM;
	else
		ret = sys_mremap(addr, old_len, new_len, flags, new_addr);
	mutex_unlock(&current->mm->context.rewrite_mutex);
	return ret;
}

SYSCALL_DEFINE3(gflux_madvise, unsigned long, start, size_t, len, int, behavior)
{
	long ret;

	if (!PAGE_ALIGNED(start))
		return -EINVAL;
	if (gflux_rewrite_reserved_range(start, len))
		return -EPERM;
	mutex_lock(&current->mm->context.rewrite_mutex);
	if ((behavior == MADV_DONTNEED || behavior == MADV_DONTNEED_LOCKED ||
	     behavior == MADV_FREE) &&
	    gflux_user_range_has_direct_exec(start, len))
		ret = -EPERM;
	else
		ret = sys_madvise(start, len, behavior);
	mutex_unlock(&current->mm->context.rewrite_mutex);
	return ret;
}

SYSCALL_DEFINE1(gflux_brk, unsigned long, brk)
{
	long ret;

	mutex_lock(&current->mm->context.rewrite_mutex);
	ret = sys_brk(brk);
	mutex_unlock(&current->mm->context.rewrite_mutex);
	return ret;
}

static long gflux_sys_mmap(unsigned long addr, unsigned long len, unsigned long prot,
			   unsigned long flags, unsigned long fd, unsigned long off)
{
	unsigned long map_prot = prot;
	unsigned int read_implies_exec = current->personality & READ_IMPLIES_EXEC;
	bool image_candidate = IS_ENABLED(CONFIG_GFLUX_EXEC_IMAGE) &&
		prot == (PROT_READ | PROT_EXEC) &&
		!(flags & (MAP_SHARED | MAP_POPULATE | MAP_LOCKED));
	long ret;

	if (offset_in_page(off))
		return -EINVAL;
	if (!IS_ENABLED(CONFIG_GFLUX_MPK) &&
	    (prot & PROT_EXEC) && (flags & MAP_SHARED))
		return -EPERM;
	if ((flags & GFLUX_MAP_FIXED_FLAGS) &&
	    gflux_rewrite_reserved_range(addr, len))
		return -EPERM;
	if ((prot & PROT_EXEC) &&
	    !(IS_ENABLED(CONFIG_GFLUX_MPK) &&
	      ((flags & MAP_SHARED) || gflux_wx_prot(prot))))
		map_prot = (prot | PROT_READ | PROT_WRITE) & ~PROT_EXEC;
	if (image_candidate)
		map_prot = PROT_READ; /* Never give the unpublished source a writable alias. */
	mutex_lock(&current->mm->context.rewrite_mutex);
	/* Resolve effective executable permissions against the resulting Linux VMA. */
	current->personality &= ~READ_IMPLIES_EXEC;
	ret = ksys_mmap_pgoff(addr, len, map_prot, flags, fd, off >> PAGE_SHIFT);
	current->personality |= read_implies_exec;
	if (!IS_ERR_VALUE(ret)) {
		long err = gflux_invalidate_exec_range(ret, len, false);
		int image_ready = 0;

		if (!err && image_candidate) {
			image_ready = gflux_exec_image_prepare(ret, PAGE_ALIGN(len));
			if (image_ready < 0) err = image_ready;
		}
		if (!err && !image_ready && ((prot & PROT_EXEC) ||
		    (read_implies_exec && (prot & PROT_READ))))
			err = gflux_protect_mapping(ret, len, prot, false);
		if (err) {
			vm_munmap(ret, len);
			ret = err;
		}
	}
	mutex_unlock(&current->mm->context.rewrite_mutex);
	return ret;
}

SYSCALL_DEFINE6(gflux_mmap, unsigned long, addr, unsigned long, len,
		unsigned long, prot, unsigned long, flags,
		unsigned long, fd, unsigned long, off)
{
	return gflux_sys_mmap(addr, len, prot, flags, fd, off);
}
