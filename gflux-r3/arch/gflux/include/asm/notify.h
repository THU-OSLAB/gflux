/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_GFLUX_NOTIFY_H
#define _ASM_GFLUX_NOTIFY_H

#include <uapi/gflux_abi.h>

/* Destination is a Linux-instance-local CPU number, not an APIC ID or UITT
 * index. r0 resolves it through the sender's protected pinned-core lease.
 * Success means the pending bit was posted, even when delivery is disabled.
 */
static inline long gflux_notify_send(unsigned long cpu, unsigned long vector)
{
	long status;

	asm volatile("int %3" : "=a"(status) : "D"(cpu), "S"(vector),
		     "i"(GFLUX_NOTIFY_SEND_VECTOR) : "memory", "cc");
	return status;
}

/*
 * R3 publishes software IRQ enable and checks pending. R0 alone claims
 * pending bits and constructs the UINTR frame, for both IPI and poll entry.
 * GCC atomic builtins keep this header usable by Linux and ABI model tests.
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

/* Keep the gFlux flags ABI: bit 0 is the software interrupt-enable state. */
static inline unsigned long
gflux_irq_flags(const struct gflux_notify_state *notify)
{
	return __atomic_load_n(&notify->state, __ATOMIC_ACQUIRE) &
	       GFLUX_NOTIFY_ENABLED;
}


static inline void gflux_irq_enable(struct gflux_notify_state *notify)
{
	if (gflux_notify_enable(notify)) {
		asm volatile("int %0" : : "i"(GFLUX_NOTIFY_POLL_VECTOR) :
			     "memory", "cc");
	}
}

static inline unsigned long gflux_irq_save(struct gflux_notify_state *notify)
{
	unsigned long flags = gflux_irq_flags(notify);

	gflux_notify_disable(notify);
	return flags;
}

static inline void gflux_irq_restore(struct gflux_notify_state *notify,
				    unsigned long flags)
{
	if (flags & GFLUX_NOTIFY_ENABLED)
		gflux_irq_enable(notify);
	else
		gflux_notify_disable(notify);
}

#endif /* _ASM_GFLUX_NOTIFY_H */
