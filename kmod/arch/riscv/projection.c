// SPDX-License-Identifier: GPL-2.0
#include "mm/alias-internal.h"

/* Host fault-around is an optional x86 backend; regular aliases remain live. */
int flux_projection_hook_init(void)
{
	return 0;
}

void flux_projection_hook_exit(void)
{
}

int flux_bind_fork_projection(struct flux_mm_ctx *ctx, unsigned long arg)
{
	return -EOPNOTSUPP;
}

void flux_projection_mm_release(struct flux_alias_mm *alias_mm)
{
}

void flux_projection_invalidate_locked(struct flux_alias_mm *alias_mm,
				       unsigned long start, unsigned long end)
{
}
