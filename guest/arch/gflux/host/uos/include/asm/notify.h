/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_GFLUX_NOTIFY_H
#define _ASM_GFLUX_NOTIFY_H

#include <asm/host_call.h>

#include <gflux/uos/abi.h>

/* Destination is a Linux-instance-local CPU number, not an APIC ID or
 * index. host resolves it through the sender's protected pinned-core lease.
 * Success means the pending bit was posted, even when delivery is disabled.
 */
static inline long gflux_notify_send(unsigned long cpu, unsigned long vector)
{
	return gflux_abi_notify_send(cpu, vector);
}

/*
 * The guest publishes software IRQ enable and checks pending. The host alone
 * claims
 * pending bits and constructs the IRQ entry frame, for both IPI and poll entry.
 * GCC atomic builtins keep this header usable by Linux and ABI model tests.
 */
static inline _Bool
gflux_notify_enable(struct gflux_notify_state *notify)
{
	__u64 old = __atomic_load_n(&notify->state, __ATOMIC_RELAXED);

	/* Only this CPU changes state. A producer always sends an ordered IPI:
	 * an earlier masked arrival leaves pending for this check; a later
	 * arrival observes enabled locally. No SC store/load rendezvous.
	 */
	__atomic_store_n(&notify->state, old | GFLUX_NOTIFY_ENABLED, __ATOMIC_RELEASE);
	return !(old & GFLUX_NOTIFY_IN_HANDLER) &&
		__atomic_load_n(&notify->pending, __ATOMIC_ACQUIRE) != 0;
}

static inline void
gflux_notify_disable(struct gflux_notify_state *notify)
{
	__u64 state = __atomic_load_n(&notify->state, __ATOMIC_RELAXED);
	__atomic_store_n(&notify->state, state & ~GFLUX_NOTIFY_ENABLED, __ATOMIC_RELEASE);
}

static inline __u64
gflux_notify_pending(const struct gflux_notify_state *notify)
{
	return __atomic_load_n(&notify->pending, __ATOMIC_ACQUIRE);
}

/* Keep the gflux flags ABI: bit 0 is the software interrupt-enable state. */
static inline unsigned long
gflux_irq_flags(const struct gflux_notify_state *notify)
{
	return __atomic_load_n(&notify->state, __ATOMIC_ACQUIRE) &
	       GFLUX_NOTIFY_ENABLED;
}


static inline void gflux_irq_enable(struct gflux_notify_state *notify)
{
	if (gflux_notify_enable(notify)) {
		gflux_abi_notify_poll();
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
