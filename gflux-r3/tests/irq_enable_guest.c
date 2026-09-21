// SPDX-License-Identifier: GPL-2.0
#include <asm/notify.h>

/* Matches the three trailing words of the r0 bring-up UserControl. */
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
	if (gflux_irq_flags(notify) == GFLUX_NOTIFY_ENABLED &&
	    gflux_notify_pending(notify) == 0 &&
	    __atomic_load_n(entered, __ATOMIC_ACQUIRE) == before + 1)
		result = 1;
out:
	__atomic_store_n(&probe->result, result, __ATOMIC_RELEASE);
}
