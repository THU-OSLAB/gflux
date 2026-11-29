/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
#ifndef _UAPI_GFLUX_TIMER_H
#define _UAPI_GFLUX_TIMER_H
#include <linux/types.h>

#define GFLUX_TIMER_PENDING (1ULL << 63)

/* A dedicated cache line in guest kernel-key memory, registered once per CPU.
 * The guest owns arm/cancel/claim; the host sidecar CASes an expired deadline to
 * pending.
 * Deadlines are absolute guest TSC ticks, with bit 63 reserved.
 */
struct gflux_timer_state {
	__u64 deadline;
	__u64 reserved[7];
} __attribute__((aligned(64)));

static inline _Bool gflux_timer_arm(struct gflux_timer_state *timer,
				  __u64 now, __u64 delta)
{
	__u64 deadline = delta ? now + delta : 0;

	if (delta && (deadline < now || deadline >= GFLUX_TIMER_PENDING))
		return 0;
	__atomic_store_n(&timer->deadline, deadline, __ATOMIC_RELEASE);
	return 1;
}

static inline _Bool gflux_timer_claim(struct gflux_timer_state *timer)
{
	__u64 old = __atomic_load_n(&timer->deadline, __ATOMIC_ACQUIRE);

	/* Only the local CPU arms, cancels or claims, with software IRQs off.
	 * A late notification must not cancel a newer, not-yet-expired arm.
	 */
	while (old & GFLUX_TIMER_PENDING) {
		if (__atomic_compare_exchange_n(&timer->deadline, &old, 0, 0,
						__ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
			return 1;
	}
	return 0;
}

_Static_assert(sizeof(struct gflux_timer_state) == 64, "timer cache line");
#endif
