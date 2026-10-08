/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _GFLUX_FNET_CONTEXT_H
#define _GFLUX_FNET_CONTEXT_H

#include <linux/preempt.h>
#include <linux/spinlock.h>

/* FastNet receives only from task-context CQ polling. Pin each poll to its
 * CPU and serialize transport state without entering the softirq path.
 */
static inline void fnet_lock(spinlock_t *lock)
{
	spin_lock(lock);
}

static inline void fnet_unlock(spinlock_t *lock)
{
	spin_unlock(lock);
}

static inline void fnet_cpu_enter(void)
{
	preempt_disable();
}

static inline void fnet_cpu_leave(void)
{
	preempt_enable();
}

#endif /* _GFLUX_FNET_CONTEXT_H */
