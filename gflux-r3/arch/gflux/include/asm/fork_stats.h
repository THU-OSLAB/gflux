/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_GFLUX_FORK_STATS_H
#define _ASM_GFLUX_FORK_STATS_H

#include <linux/compiler.h>
#include <linux/ktime.h>
#include <linux/types.h>

enum gflux_fork_phase {
	GFLUX_FORK_PREPARE,
	GFLUX_FORK_VMA_COPY,
	GFLUX_FORK_HOST_COPY,
	GFLUX_FORK_FINISH,
	GFLUX_FORK_UNALIAS,
	GFLUX_FORK_ABORT_COPY,
	GFLUX_FORK_PHASES,
};

#ifdef CONFIG_GFLUX_FORK_STATS
extern bool gflux_fork_stats_enabled;

void gflux_fork_stats_end(enum gflux_fork_phase phase, u64 start);

static inline u64 gflux_fork_stats_start(void)
{
	if (unlikely(READ_ONCE(gflux_fork_stats_enabled)))
		return ktime_get_ns();
	return 0;
}
#else
static inline u64 gflux_fork_stats_start(void)
{
	return 0;
}

static inline void gflux_fork_stats_end(enum gflux_fork_phase phase, u64 start)
{
}
#endif

#endif /* _ASM_GFLUX_FORK_STATS_H */
