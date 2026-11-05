// SPDX-License-Identifier: GPL-2.0
#include <asm/notify.h>

/* Matches irq_ready/release/result in the r0 bring-up UserControl. */
struct irq_probe {
	__u64 ready;
	__u64 release;
	__u64 result;
};

__attribute__((section(".user_text")))
void gflux_irq_enable_probe(struct gflux_notify_state *notify,
			   struct irq_probe *probe, const __u64 *entered)
{
	unsigned long outer, inner;
	__u64 before = __atomic_load_n(entered, __ATOMIC_ACQUIRE);
	__u64 result = 2; /* success=1; distinct nonzero value reports failure */

	outer = gflux_irq_save(notify);
	inner = gflux_irq_save(notify);
	__atomic_store_n(&probe->ready, 1, __ATOMIC_RELEASE);
	while (!__atomic_load_n(&probe->release, __ATOMIC_ACQUIRE))
		asm volatile("pause");
	if (outer != GFLUX_NOTIFY_ENABLED || inner != 0)
		goto out;
	if (gflux_notify_pending(notify) == 0)
		goto out;
	gflux_irq_restore(notify, inner);
	if (gflux_irq_flags(notify) != 0 ||
	    __atomic_load_n(entered, __ATOMIC_ACQUIRE) != before)
		goto out;

	/* The producer suppressed its IPI. This restore must deliver through the
	 * real DPL3 gate before returning to the following instruction.
	 */
	gflux_irq_restore(notify, outer);
	/* The common SYSCALL gate must also return normally with no pending bit. */
	if (gflux_abi_notify_poll() != GFLUX_GATE_SUCCESS ||
	    gflux_abi_syscall1(GFLUX_R0_SYSCALL_NOTIFY_POLL, 1) != GFLUX_GATE_INVALID_ARGUMENT)
		goto out;
	if (gflux_irq_flags(notify) == GFLUX_NOTIFY_ENABLED &&
	    gflux_notify_pending(notify) == 0 &&
	    __atomic_load_n(entered, __ATOMIC_ACQUIRE) == before + 1)
		result = 1;
out:
	__atomic_store_n(&probe->result, result, __ATOMIC_RELEASE);
}

struct send_probe {
	__u64 logical_id;
	__u64 target;
	__u64 arm;
	__u64 result;
};

/* Vector 1 is gFlux's timer vector. It must reach CPL3, never r0 TLB work. */

__attribute__((section(".user_text")))
void gflux_notification_send_probe(struct gflux_notify_state *notify,
				   struct send_probe *probe, const __u64 *entered)
{
	unsigned long flags;
	__u64 before, result = 2;

	while (!__atomic_load_n(&probe->arm, __ATOMIC_ACQUIRE))
		asm volatile("pause");
	before = __atomic_load_n(entered, __ATOMIC_ACQUIRE);
	flags = gflux_irq_save(notify);
	if (gflux_notify_send(~0UL, GFLUX_NOTIFY_TIMER) != GFLUX_GATE_INVALID_ARGUMENT ||
	    gflux_notify_send(probe->logical_id, GFLUX_NOTIFY_BITS) != GFLUX_GATE_INVALID_ARGUMENT ||
	    gflux_notify_send(GFLUX_MAX_R0CPUS - 1, GFLUX_NOTIFY_TIMER) != GFLUX_GATE_PERMISSION_DENIED)
		goto out;
	if (gflux_notify_pending(notify) != 0)
		goto out;
	if (gflux_notify_send(probe->logical_id, GFLUX_NOTIFY_TIMER) != GFLUX_GATE_SUCCESS)
		goto out;
	if (gflux_notify_pending(notify) != (1ULL << GFLUX_NOTIFY_TIMER))
		goto out;
	gflux_irq_restore(notify, flags);
	if (__atomic_load_n(entered, __ATOMIC_ACQUIRE) != before + 1 ||
	    gflux_notify_pending(notify) != 0)
		goto out;
	if (gflux_notify_send(probe->target, GFLUX_NOTIFY_TIMER) != GFLUX_GATE_SUCCESS)
		goto out;
	result = 1;
out:
	__atomic_store_n(&probe->result, result, __ATOMIC_RELEASE);
}
