/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_GFLUX_NOTIFY_H
#define _ASM_GFLUX_NOTIFY_H

#include <uapi/gflux_abi.h>

/*
 * Ring 3 owns only the ENABLED transition. r0 owns pending-bit consumption,
 * IN_HANDLER, frame construction, and handler return. GCC atomic builtins keep
 * this header usable by both the Linux port and the host-side ABI test.
 */
static inline _Bool
gflux_notify_enable(struct gflux_notify_state *notify)
{
	__u64 old;

	old = __atomic_fetch_or(&notify->state, GFLUX_NOTIFY_ENABLED,
				__ATOMIC_SEQ_CST);
	if (old & GFLUX_NOTIFY_IN_HANDLER)
		return 0;

	/*
	 * This SC load is the consumer half of the lost-wakeup rendezvous. If
	 * it misses a producer, the producer's SC state update observes ENABLED.
	 */
	if (__atomic_load_n(&notify->pending, __ATOMIC_SEQ_CST) != 0) {
		__atomic_fetch_or(&notify->state, GFLUX_NOTIFY_KICK,
				  __ATOMIC_SEQ_CST);
		return 1;
	}
	return 0;
}

static inline void
gflux_notify_disable(struct gflux_notify_state *notify)
{
	__atomic_fetch_and(&notify->state, ~GFLUX_NOTIFY_ENABLED,
			   __ATOMIC_RELEASE);
}

static inline __u64
gflux_notify_pending(const struct gflux_notify_state *notify)
{
	return __atomic_load_n(&notify->pending, __ATOMIC_ACQUIRE);
}

#endif /* _ASM_GFLUX_NOTIFY_H */

