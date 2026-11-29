// SPDX-License-Identifier: GPL-2.0
/* Linux VMA syscalls for the runtime-owned header and return interval. */
#include <linux/err.h>
#include <linux/mm.h>
#include <linux/mman.h>
#include <linux/mempolicy.h>
#include <linux/overflow.h>
#include <linux/personality.h>
#include <linux/sched/mm.h>
#include <linux/syscalls.h>

#include <asm/aspace.h>
#include <asm/mmu.h>
#include <asm/runtime.h>
#include <asm/syscalls.h>

#define GFLUX_MAP_FIXED_FLAGS (MAP_FIXED | MAP_FIXED_NOREPLACE)

/* The runtime header, call gates and return targets are guest-owned. Linux
 * mm syscalls must never split, remap or protect that interval.
 */
static __always_inline bool gflux_runtime_reserved_range(unsigned long start,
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

static long gflux_mprotect_range(unsigned long start, size_t len,
				 unsigned long prot)
{
	if (gflux_runtime_reserved_range(start, len))
		return start < PAGE_SIZE ?
			(offset_in_page(start) ? -EINVAL : -ENOMEM) : -EPERM;
	return sys_mprotect(start, len, prot);
}

SYSCALL_DEFINE3(gflux_mprotect, unsigned long, start, size_t, len,
		unsigned long, prot)
{
	return gflux_mprotect_range(start, len, prot);
}

SYSCALL_DEFINE2(gflux_munmap, unsigned long, addr, size_t, len)
{
	if (gflux_runtime_reserved_range(addr, len))
		return -EPERM;
	return vm_munmap(addr, len);
}

SYSCALL_DEFINE5(gflux_mremap, unsigned long, addr, unsigned long, old_len,
		unsigned long, new_len, unsigned long, flags,
		unsigned long, new_addr)
{
	if (!PAGE_ALIGNED(addr))
		return -EINVAL;
	if (gflux_runtime_reserved_range(addr, old_len) ||
	    ((flags & MREMAP_FIXED) &&
	     gflux_runtime_reserved_range(new_addr, new_len)))
		return -EPERM;
	return sys_mremap(addr, old_len, new_len, flags, new_addr);
}

SYSCALL_DEFINE3(gflux_madvise, unsigned long, start, size_t, len, int, behavior)
{
	if (!PAGE_ALIGNED(start))
		return -EINVAL;
	if (gflux_runtime_reserved_range(start, len))
		return -EPERM;
	return sys_madvise(start, len, behavior);
}

static long gflux_sys_mmap(unsigned long addr, unsigned long len, unsigned long prot,
			   unsigned long flags, unsigned long fd, unsigned long off)
{
	unsigned int read_implies_exec = current->personality & READ_IMPLIES_EXEC;
	long ret;

	if (offset_in_page(off))
		return -EINVAL;
	if ((flags & GFLUX_MAP_FIXED_FLAGS) &&
	    gflux_runtime_reserved_range(addr, len))
		return -EPERM;
	/* Resolve effective executable permissions against the resulting Linux VMA. */
	current->personality &= ~READ_IMPLIES_EXEC;
	ret = ksys_mmap_pgoff(addr, len, prot, flags, fd, off >> PAGE_SHIFT);
	current->personality |= read_implies_exec;
	return ret;
}

SYSCALL_DEFINE6(gflux_mmap, unsigned long, addr, unsigned long, len,
		unsigned long, prot, unsigned long, flags,
		unsigned long, fd, unsigned long, off)
{
	return gflux_sys_mmap(addr, len, prot, flags, fd, off);
}
