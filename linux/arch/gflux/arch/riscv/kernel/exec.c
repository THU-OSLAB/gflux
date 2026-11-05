// SPDX-License-Identifier: GPL-2.0
/* RV64 executable bytes are validated before X permission is published. */
#include <linux/mm.h>
#include <linux/mman.h>
#include <linux/err.h>
#include <linux/overflow.h>
#include <linux/sched.h>
#include <linux/syscalls.h>
#include <asm/host_mm.h>
#include <asm/exec_range.h>
#include <asm/host_cpu.h>
#include <asm/host_ops.h>
#include <asm/processor.h>
#include <asm/syscalls.h>
#include <uapi/asm/flux_ops.h>
#include <uapi/asm/mpk.h>

#define FLUX_MAP_FIXED_FLAGS (MAP_FIXED | MAP_FIXED_NOREPLACE)

static __always_inline bool flux_rewrite_reserved_range(unsigned long start,
							unsigned long len)
{
	if (!len)
		return false;
	if (start < PAGE_SIZE)
		return true;
	if (start >= FLUX_RODATA_ADDR + 8192)
		return false;

	return start >= FLUX_RODATA_ADDR || len > FLUX_RODATA_ADDR - start;
}

static __always_inline bool flux_wx_prot(unsigned long prot)
{
	return (prot & (PROT_WRITE | PROT_EXEC)) == (PROT_WRITE | PROT_EXEC);
}

static bool flux_user_range_has_flags(unsigned long start, unsigned long len,
				      vm_flags_t flags)
{
	struct vm_area_struct *vma;
	unsigned long end;
	bool shared = false;
	VMA_ITERATOR(iterator, current->mm, start);

	if (!current->mm || !len || check_add_overflow(start, len, &end))
		return false;

	mmap_read_lock(current->mm);
	for_each_vma_range(iterator, vma, end)
	{
		if (vma->vm_end > start && (vma->vm_flags & flags)) {
			shared = true;
			break;
		}
	}
	mmap_read_unlock(current->mm);
	return shared;
}

static bool flux_user_range_has_direct_exec(unsigned long start,
					    unsigned long len)
{
	return flux_user_range_has_flags(start, len, VM_EXEC);
}

/* Range claims precede mmap locks; no sleeping occurs under the index lock. */
static int span_from_length(struct flux_exec_span *span, unsigned long start,
			    unsigned long len)
{
	unsigned long bytes;

	if (len > ULONG_MAX - (PAGE_SIZE - 1))
		return -EINVAL;
	bytes = max(PAGE_ALIGN(len), 1UL);
	span->start = start;
	if (check_add_overflow(start, bytes - 1, &span->last))
		return -ENOMEM;
	return 0;
}

static struct flux_exec_range *lock_mapping_range(unsigned long start,
						  unsigned long len)
{
	struct flux_exec_span span;
	int error;

	error = span_from_length(&span, start, len);
	if (error)
		return ERR_PTR(error);
	return flux_exec_range_acquire(current->mm, &span, 1);
}

/* Rewriting must fault pages in even when the VMA has VM_LOCKONFAULT. */
static long flux_populate_rewrite_range(unsigned long start, unsigned long len)
{
	unsigned long nr_pages = len >> PAGE_SHIFT;
	long ret;

	while (nr_pages) {
		/* The transaction has already granted temporary write access. */
		ret = get_user_pages_unlocked(start, nr_pages, NULL,
					      FOLL_WRITE);
		if (ret <= 0)
			return ret ? ret : -EFAULT;
		start += ret << PAGE_SHIFT;
		nr_pages -= ret;
	}
	return 0;
}

static long flux_protect_user_range(struct flux_exec_range *range,
				    unsigned long start, unsigned long len,
				    unsigned long final_prot)
{
	unsigned long rewrite_len;
	unsigned int read_implies_exec;
	unsigned long rewrite_prot = (final_prot | PROT_READ | PROT_WRITE) &
				     ~PROT_EXEC;
	unsigned long failure_prot = final_prot & ~(PROT_WRITE | PROT_EXEC);
	long ret;

	/* RV64 has no patched bytes or records to restore when withdrawing X. */
	if (!len || !(final_prot & PROT_EXEC))
		return sys_mprotect(start, len, final_prot);
	if (len > ULONG_MAX - (PAGE_SIZE - 1))
		return -EINVAL;
	if (flux_wx_prot(final_prot))
		return -EPERM;
	rewrite_len = PAGE_ALIGN(len);
	if (flux_user_range_has_flags(start, rewrite_len, VM_SHARED))
		return -EPERM;

	read_implies_exec = current->personality & READ_IMPLIES_EXEC;
	current->personality &= ~READ_IMPLIES_EXEC;
	/*
	 * Reclaim checks the published subset under the PTE lock. Publication
	 * precedes GUP, so an older reclaim finishes before population, while
	 * a later reclaim preserves the resident PTE through final protection.
	 */
	flux_exec_range_publish(range, start, start + rewrite_len);
	ret = sys_mprotect(start, rewrite_len, rewrite_prot);
	if (ret)
		goto out;
	ret = flux_populate_rewrite_range(start, rewrite_len);
	if (ret)
		goto fail_closed;
#ifndef CONFIG_GFLUX_UPF_MM
	/* The projection backend must recreate host aliases after mprotect. */
	{
		unsigned long address;

		for (address = start; address < start + rewrite_len;
		     address += PAGE_SIZE) {
			if (!flux_repair_present_user_alias_blocking(
				    current->mm, address)) {
				ret = -EFAULT;
				goto fail_closed;
			}
		}
	}
#endif
	ret = flux_host_mm_rekey_aliases(start, rewrite_len >> PAGE_SHIFT,
					 FLUX_MPK_KERNEL_PKEY);
	if (ret)
		goto fail_closed;
	/* direct-libc does not rewrite RV64 bytes; this call performs the scan. */
	ret = flux_ops_rewrite_exec((void *)start, rewrite_len);
	if (ret)
		goto fail_closed;
	ret = flux_host_flush_icache(start, start + rewrite_len, 0);
	if (ret)
		goto fail_closed;
	/* Revoke W before the native PTE publishes X and the application key. */
	ret = sys_mprotect(start, rewrite_len, final_prot);
	if (!ret)
		goto out;

fail_closed:
	/*
	 * mprotect also restores the application key. Do not first expose a
	 * partially scanned RW mapping by rekeying it ahead of W withdrawal.
	 * A failed cleanup leaves any unrepaired pages monitor-only and NX.
	 */
	sys_mprotect(start, rewrite_len, failure_prot);
out:
	flux_exec_range_publish(range, 0, 0);
	current->personality |= read_implies_exec;
	return ret;
}

static long flux_protect_mapping(struct flux_exec_range *range,
				 unsigned long start, unsigned long len,
				 unsigned long prot)
{
	unsigned long end;
	unsigned long cursor;
	bool read_implies_exec = (prot & PROT_READ) &&
				 (current->personality & READ_IMPLIES_EXEC);
	long ret = 0;

	if (!(prot & PROT_EXEC) && !read_implies_exec)
		return flux_protect_user_range(range, start, len, prot);
	if (offset_in_page(start) || len > ULONG_MAX - (PAGE_SIZE - 1))
		return -EINVAL;
	len = PAGE_ALIGN(len);
	if (check_add_overflow(start, len, &end))
		return -ENOMEM;
	for (cursor = start; cursor < end;) {
		struct vm_area_struct *vma;
		unsigned long next;
		unsigned long scan_end;
		unsigned long final_prot = prot;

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
			ret = flux_protect_user_range(
				range, cursor, scan_end - cursor, final_prot);
			if (ret)
				return ret;
		}
		/*
		 * A later file extension must not introduce unvalidated executable
		 * pages. Fail closed rather than publish an unbacked RX tail.
		  */
		if (scan_end < next)
			return -EINVAL;
		cursor = next;
	}
	return ret;
}

SYSCALL_DEFINE3(flux_mprotect, unsigned long, start, size_t, len, unsigned long,
		prot)
{
	struct flux_exec_range *range;
	long ret;

	if (!IS_ENABLED(CONFIG_GFLUX_RISCV_MPK))
		return sys_mprotect(start, len, prot);
	if (flux_rewrite_reserved_range(start, len))
		return start < PAGE_SIZE ?
			       (offset_in_page(start) ? -EINVAL : -ENOMEM) :
			       -EPERM;
	range = lock_mapping_range(start, len);
	if (IS_ERR(range))
		return PTR_ERR(range);
	ret = flux_protect_mapping(range, start, len, prot);
	flux_exec_range_release(range);
	return ret;
}

SYSCALL_DEFINE2(flux_munmap, unsigned long, addr, size_t, len)
{
	struct flux_exec_range *range;
	long ret;

	if (!IS_ENABLED(CONFIG_GFLUX_RISCV_MPK))
		return vm_munmap(addr, len);
	if (flux_rewrite_reserved_range(addr, len))
		return -EPERM;
	range = lock_mapping_range(addr, len);
	if (IS_ERR(range))
		return PTR_ERR(range);
	ret = vm_munmap(addr, len);
	flux_exec_range_release(range);
	return ret;
}

static long flux_mremap_locked(unsigned long addr, unsigned long old_len,
			       unsigned long new_len, unsigned long flags,
			       unsigned long new_addr)
{
	if (!PAGE_ALIGNED(addr))
		return -EINVAL;
	if (flux_rewrite_reserved_range(addr, old_len) ||
	    ((flags & MREMAP_FIXED) &&
	     flux_rewrite_reserved_range(new_addr, new_len)))
		return -EPERM;
	/*
	 * Linux can relocate only the VMA containing addr. A range extending
	 * into an executable neighbor is rejected by Linux's source-size check;
	 * that neighbor must not turn EFAULT into an architecture policy error.
	 * Moving the executable source itself still needs rewrite relocation.
	 */
	if ((flags || new_len > old_len) &&
	    flux_user_range_has_direct_exec(addr, 1))
		return -EPERM;
	return sys_mremap(addr, old_len, new_len, flags, new_addr);
}

SYSCALL_DEFINE5(flux_mremap, unsigned long, addr, unsigned long, old_len,
		unsigned long, new_len, unsigned long, flags, unsigned long,
		new_addr)
{
	struct flux_exec_span spans[2];
	struct flux_exec_range *range;
	unsigned int count = 1;
	long ret;

	if (!IS_ENABLED(CONFIG_GFLUX_RISCV_MPK))
		return sys_mremap(addr, old_len, new_len, flags, new_addr);
	if ((flags & MREMAP_MAYMOVE) && !(flags & MREMAP_FIXED)) {
		/* Linux selects the destination under its mmap write lock. */
		spans[0] = (struct flux_exec_span){ 0, TASK_SIZE - 1 };
	} else {
		ret = span_from_length(&spans[0], addr, max(old_len, new_len));
		if (ret)
			return ret;
		if (flags & MREMAP_FIXED) {
			ret = span_from_length(&spans[1], new_addr, new_len);
			if (ret)
				return ret;
			count = 2;
		}
	}
	range = flux_exec_range_acquire(current->mm, spans, count);
	if (IS_ERR(range))
		return PTR_ERR(range);
	ret = flux_mremap_locked(addr, old_len, new_len, flags, new_addr);
	flux_exec_range_release(range);
	return ret;
}

SYSCALL_DEFINE3(flux_madvise, unsigned long, start, size_t, len, int, behavior)
{
	struct flux_exec_range *range;
	long ret;

	if (!IS_ENABLED(CONFIG_GFLUX_RISCV_MPK))
		return sys_madvise(start, len, behavior);
	if (!PAGE_ALIGNED(start))
		return -EINVAL;
	if (flux_rewrite_reserved_range(start, len))
		return -EPERM;
	range = lock_mapping_range(start, len);
	if (IS_ERR(range))
		return PTR_ERR(range);
	if ((behavior == MADV_DONTNEED || behavior == MADV_DONTNEED_LOCKED ||
	     behavior == MADV_FREE) &&
	    flux_user_range_has_direct_exec(start, len))
		ret = -EPERM;
	else
		ret = sys_madvise(start, len, behavior);
	flux_exec_range_release(range);
	return ret;
}

long flux_sys_mmap(unsigned long addr, unsigned long len, unsigned long prot,
		   unsigned long flags, unsigned long fd, unsigned long off)
{
	struct flux_exec_range *range;
	unsigned long map_prot = prot;
	unsigned int read_implies_exec = current->personality &
					 READ_IMPLIES_EXEC;
	long ret;

	if (!IS_ENABLED(CONFIG_GFLUX_RISCV_MPK)) {
		if (offset_in_page(off))
			return -EINVAL;
		return ksys_mmap_pgoff(addr, len, prot, flags, fd,
				       off >> PAGE_SHIFT);
	}
	if (offset_in_page(off))
		return -EINVAL;
	if ((prot & PROT_EXEC) && ((flags & MAP_SHARED) || flux_wx_prot(prot)))
		return -EPERM;
	if ((flags & FLUX_MAP_FIXED_FLAGS) &&
	    flux_rewrite_reserved_range(addr, len))
		return -EPERM;
	if (prot & PROT_EXEC)
		map_prot = (prot | PROT_READ | PROT_WRITE) & ~PROT_EXEC;
	if (flags & FLUX_MAP_FIXED_FLAGS)
		range = lock_mapping_range(addr, len);
	else
		range = lock_mapping_range(0, TASK_SIZE);
	if (IS_ERR(range))
		return PTR_ERR(range);
	if (!(flags & FLUX_MAP_FIXED_FLAGS))
		flux_exec_range_prepare_mmap(range);
	/* Resolve effective executable permissions against the resulting Linux VMA. */
	current->personality &= ~READ_IMPLIES_EXEC;
	ret = ksys_mmap_pgoff(addr, len, map_prot, flags, fd,
			      off >> PAGE_SHIFT);
	current->personality |= read_implies_exec;
	if (!IS_ERR_VALUE(ret)) {
		long error = 0;

		if ((prot & PROT_EXEC) ||
		    (read_implies_exec && (prot & PROT_READ)))
			error = flux_protect_mapping(range, ret, len, prot);
		if (error) {
			vm_munmap(ret, len);
			ret = error;
		}
	}
	flux_exec_range_release(range);
	return ret;
}

SYSCALL_DEFINE6(flux_mmap, unsigned long, addr, unsigned long, len,
		unsigned long, prot, unsigned long, flags, unsigned long, fd,
		unsigned long, off)
{
	return flux_sys_mmap(addr, len, prot, flags, fd, off);
}
