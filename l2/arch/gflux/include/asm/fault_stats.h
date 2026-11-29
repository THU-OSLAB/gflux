/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_GFLUX_FAULT_STATS_H
#define _ASM_GFLUX_FAULT_STATS_H

#include <linux/compiler.h>

enum gflux_fault_event {
	GFLUX_FAULT_RESOLVER_RETRY,
	GFLUX_FAULT_RESOLVER_ERROR,
	GFLUX_FAULT_VMA_DENIED,
	GFLUX_FAULT_VMA_MISSING,
	GFLUX_FAULT_ATOMIC_GUARD,
	GFLUX_FAULT_EVENT_COUNT,
};

#ifdef CONFIG_GFLUX_FAULT_STATS
extern bool gflux_fault_stats_enabled;
void __gflux_fault_note(enum gflux_fault_event event);

static inline void gflux_fault_note(enum gflux_fault_event event)
{
	if (unlikely(READ_ONCE(gflux_fault_stats_enabled)))
		__gflux_fault_note(event);
}
#else
static inline void gflux_fault_note(enum gflux_fault_event event)
{
}
#endif

#endif /* _ASM_GFLUX_FAULT_STATS_H */
