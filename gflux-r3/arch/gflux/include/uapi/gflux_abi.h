/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _UAPI_GFLUX_ABI_H
#define _UAPI_GFLUX_ABI_H

#include <linux/types.h>

#define GFLUX_ABI_MAGIC 0x584c4647U
#define GFLUX_ABI_VERSION 1U

#define GFLUX_NOTIFY_ENABLED (1ULL << 0)
#define GFLUX_NOTIFY_IN_HANDLER (1ULL << 1)
#define GFLUX_NOTIFY_KICK (1ULL << 2)

/*
 * One cache line shared by gflux-r0 and a pinned ring-3 vCPU. Atomic accesses
 * must use the ordering documented by gflux-r0/src/notify.rs; plain loads and
 * stores are not ABI compliant.
 */
struct gflux_notify_state {
	__u64 state;
	__u64 pending;
	__u8 reserved[48];
} __attribute__((aligned(64)));

_Static_assert(sizeof(struct gflux_notify_state) == 64,
	       "gflux notification ABI must occupy one cache line");
_Static_assert(__alignof__(struct gflux_notify_state) == 64,
	       "gflux notification ABI must be cache-line aligned");

#endif /* _UAPI_GFLUX_ABI_H */
