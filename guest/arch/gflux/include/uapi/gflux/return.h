/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
#ifndef _UAPI_GFLUX_RETURN_H
#define _UAPI_GFLUX_RETURN_H

#define GFLUX_RETURN_VARIANTS 6
#define GFLUX_RETURN_TAIL_STRIDE 128
#define GFLUX_RETURN_HEADER_OFFSET 64
#define GFLUX_RETURN_TARGET_STRIDE 64
/* The host certifies that hardware instruction breakpoints remain disabled. */
#define GFLUX_RETURN_POLICY_RF_SAFE (1ULL << 0)

#ifndef __ASSEMBLY__
#include <linux/types.h>

/* The first 17 words are consumed by POPs; RIP is an indirect JMP target.
 * Protected guest storage is immutable from publication through the final JMP.
 */
struct gflux_return_context {
	__u64 gprs[15];
	__u64 flags, sp, ip, fsbase, pkru, enabled, root, task;
};

struct gflux_return_registration {
	__u64 record, current_task, start, end;
};

_Static_assert(sizeof(struct gflux_return_context) == 184, "return context ABI");
_Static_assert(__builtin_offsetof(struct gflux_return_context, ip) == 136,
	"return context ABI RIP offset");
#endif
#endif
