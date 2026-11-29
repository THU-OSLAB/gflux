// SPDX-License-Identifier: GPL-2.0
/* Linux owns native hardware PTEs/COW; host binds roots and fences TLBs. */
#include <linux/mm.h>
#include <linux/rmap.h>
#include <asm/gflux-rmap-api.h>
#include <linux/irqflags.h>
#include <linux/overflow.h>
#include <linux/percpu.h>
#include <linux/sched.h>
#include <linux/slab.h>
#include <linux/swap.h>
#include <linux/pagewalk.h>

#include <asm/aspace.h>
#include <asm/return.h>
#include <asm/r0_call.h>

#include <uapi/gflux/boot.h>

static DEFINE_PER_CPU(u64, gflux_active_mm_handle);
static DEFINE_PER_CPU(unsigned long, gflux_active_root);

/* Usually this is current->active_mm, including a kernel thread's borrowed
 * root. Explicit template switches (e.g. MM diagnostics) may differ: return
 * records must describe hardware, not infer it from the software reference.
 * Zero is the pre-switch boot state.
 */
unsigned long gflux_aspace_root(void)
{
	return this_cpu_read(gflux_active_root) ?: __pa(init_mm.pgd);
}

int gflux_aspace_init(struct mm_struct *mm)
{
	long result;

	mm->context.aspace_handle = 0;
	result = gflux_abi_syscall3(GFLUX_R0_SYSCALL_MM_CREATE, __pa(mm->pgd),
				   mm == &init_mm, 0);
	if (result == -ENOMEM && mm != &init_mm) {
		/* The bounded host capability table can fill before the PT reserve.
		 * Retired task tails still own mm_count until RCU and their deferred
		 * cleanup finish. Do not reclaim a live root or increase the limit.
		 * mm_init has not published this new mm or taken its return_mutex.
		 */
		gflux_return_reclaim();
		result = gflux_abi_syscall3(GFLUX_R0_SYSCALL_MM_CREATE, __pa(mm->pgd), 0, 0);
		pr_info_ratelimited("gflux root reclaim: recovered=%u\n", result >= 0);
	}
	if (result < 0) {
		pr_warn_ratelimited("gflux root registration failed: error=%ld\n", result);
		return result;
	}
	mm->context.aspace_handle = result;
	return 0;
}

/* Linux's borrowed active_mm may remain while hardware uses the kernel root.
 * Call only in the scheduler's IRQ-off interval, as for switch_mm().
 */
bool gflux_aspace_is_active(struct mm_struct *mm)
{
	return this_cpu_read(gflux_active_mm_handle) ==
		(mm ? mm->context.aspace_handle : 0);
}

int gflux_aspace_switch(struct mm_struct *mm)
{
	u64 handle = mm ? mm->context.aspace_handle : 0;
	unsigned long flags;
	long result = 0;

	/* Keep the CPU-local cache and r0's active reference in one scheduling
	 * interval. Hardware TLB IPIs remain independent of software IRQ flags.
	 */
	local_irq_save(flags);
	if (this_cpu_read(gflux_active_mm_handle) == handle)
		goto out;
	gflux_return_invalidate();
	result = gflux_abi_syscall3(GFLUX_R0_SYSCALL_MM_SWITCH, handle, 0, 0);
	if (!result) {
		this_cpu_write(gflux_active_mm_handle, handle);
		this_cpu_write(gflux_active_root, __pa(mm ? mm->pgd : init_mm.pgd));
	}
out:
	local_irq_restore(flags);
	return result;
}

void gflux_aspace_release(struct mm_struct *mm)
{
	u64 handle = mm->context.aspace_handle;
	unsigned long flags;

	if (!handle)
		return;
	/* pgd_free unregisters before Linux can recycle the native PGD. Borrowed
	 * roots hold Linux mm_count and are switched out before their last drop;
	 * The host must not retain an active reference beyond that Linux lifetime.
	 */
	local_irq_save(flags);
	if (this_cpu_read(gflux_active_mm_handle) == handle)
		BUG_ON(gflux_aspace_switch(NULL));
	BUG_ON(gflux_abi_syscall3(GFLUX_R0_SYSCALL_MM_DESTROY, handle, 0, 0));
	mm->context.aspace_handle = 0;
	local_irq_restore(flags);
}

int gflux_aspace_invalidate(struct mm_struct *mm, unsigned long start, unsigned long end)
{
	int result;

	if (!mm || !mm->context.aspace_handle || start >= end)
		return 0;
	result = gflux_abi_syscall3(GFLUX_R0_SYSCALL_MM_INVALIDATE,
				 mm->context.aspace_handle, start, end);
	return result;
}

