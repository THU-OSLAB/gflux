// SPDX-License-Identifier: GPL-2.0
/* Linux owns software PTEs and COW; r0 owns CR3 roots and hardware entries. */
#include <linux/mm.h>
#include <linux/irqflags.h>
#include <linux/overflow.h>
#include <linux/percpu.h>
#include <asm/guest_mm.h>
#include <uapi/asm/gflux_boot.h>

static DEFINE_PER_CPU(u64, gflux_active_mm_handle);

/* Keep the r0 software-PTE decoder tied to the real architecture encoding. */
static_assert(_PAGE_PRESENT == 0x001 && _PAGE_XOL == 0x004);
static_assert(_PAGE_PSE == 0x008 && _PAGE_PROTNONE == 0x010);
static_assert(_PAGE_RW == 0x020 && _PAGE_USER == 0x040);
static_assert(_PAGE_ACCESSED == 0x080 && _PAGE_DIRTY == 0x100);
static_assert(_PAGE_UFFD_WP == 0x200 && _PAGE_EXEC == 0x800);

static long mm_service(unsigned long operation, unsigned long first,
		       unsigned long second, unsigned long third)
{
	long result = operation;

	asm volatile("int %4" : "+a"(result) : "D"(first), "S"(second),
		     "d"(third), "i"(GFLUX_SERVICE_VECTOR) : "memory", "cc");
	return result;
}

int gflux_guest_mm_init(struct mm_struct *mm)
{
	long result;

	mm->context.guest_handle = 0;
	result = mm_service(GFLUX_SERVICE_MM_CREATE, (unsigned long)mm->pgd, 0, 0);
	if (result < 0)
		return result;
	mm->context.guest_handle = result;
	return 0;
}

int gflux_guest_mm_switch(struct mm_struct *mm)
{
	u64 handle = mm ? mm->context.guest_handle : 0;
	unsigned long flags;
	long result = 0;

	/* Keep the CPU-local cache and r0's active reference in one scheduling
	 * interval. Hardware TLB IPIs remain independent of software IRQ flags.
	 */
	local_irq_save(flags);
	if (this_cpu_read(gflux_active_mm_handle) == handle)
		goto out;
	result = mm_service(GFLUX_SERVICE_MM_SWITCH, handle, 0, 0);
	if (!result)
		this_cpu_write(gflux_active_mm_handle, handle);
out:
	local_irq_restore(flags);
	return result;
}

void gflux_guest_mm_release(struct mm_struct *mm)
{
	u64 handle = mm->context.guest_handle;
	unsigned long flags;

	if (!handle)
		return;
	/* pgd_free unregisters before Linux can recycle the shared software PGD.
	 * Kernel tasks use the template, so no lazy execution reference may keep
	 * a released mm alive behind Linux's reference count.
	 */
	local_irq_save(flags);
	if (this_cpu_read(gflux_active_mm_handle) == handle)
		BUG_ON(gflux_guest_mm_switch(NULL));
	BUG_ON(mm_service(GFLUX_SERVICE_MM_DESTROY, handle, 0, 0));
	mm->context.guest_handle = 0;
	local_irq_restore(flags);
}

int gflux_guest_mm_sync(struct mm_struct *mm, unsigned long address, unsigned long pages)
{
	unsigned long length, end;

	if (!mm || !mm->context.guest_handle)
		return -EINVAL;
	if (check_mul_overflow(pages, PAGE_SIZE, &length) ||
	    check_add_overflow(address, length, &end))
		return -EINVAL;
	while (pages) {
		unsigned long batch = min(pages, (unsigned long)PTRS_PER_PTE);
		long result = mm_service(GFLUX_SERVICE_MM_SYNC, mm->context.guest_handle,
					 address, batch);

		if (result) {
			/* PTE setters cannot propagate installation errors. Never
			 * leave an older hardware alias after Linux publishes a new
			 * PFN and drops the old page's reference. Revoke the failed
			 * batch and all not-yet-attempted pages before returning.
			 */
			BUG_ON(gflux_guest_mm_invalidate(mm, address, end));
			return result;
		}
		address += batch * PAGE_SIZE;
		pages -= batch;
	}
	return 0;
}

int gflux_guest_mm_reserve(struct mm_struct *mm, unsigned long address, unsigned long length)
{
	if (!mm || !mm->context.guest_handle)
		return -EINVAL;
	/* No second VMA tree is required in r0: this validates that Linux's
	 * chosen interval cannot replace infrastructure, without a host mmap.
	 */
	return mm_service(GFLUX_SERVICE_MM_RESERVE, mm->context.guest_handle,
			  address, length);
}

int gflux_guest_mm_invalidate(struct mm_struct *mm, unsigned long start, unsigned long end)
{
	if (!mm || !mm->context.guest_handle || start >= end)
		return 0;
	return mm_service(GFLUX_SERVICE_MM_INVALIDATE, mm->context.guest_handle, start, end);
}
