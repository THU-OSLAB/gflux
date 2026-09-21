/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _UAPI_GFLUX_ABI_H
#define _UAPI_GFLUX_ABI_H

#include <linux/types.h>

#define GFLUX_ABI_MAGIC 0x584c4647U
#define GFLUX_ABI_VERSION 1U

#define GFLUX_NOTIFY_ENABLED (1ULL << 0)
#define GFLUX_NOTIFY_IN_HANDLER (1ULL << 1)
#define GFLUX_NOTIFY_KICK (1ULL << 2)

#define GFLUX_NOTIFY_VECTOR 0xf1U
#define GFLUX_NOTIFY_RETURN_VECTOR 0xf2U
#define GFLUX_FAULT_RETURN_VECTOR 0xf3U
#define GFLUX_FAULT_SUCCESS_VECTOR 0xf4U
#define GFLUX_REGISTER_HANDLERS_VECTOR 0xf5U

#define GFLUX_CACHE_LINE_SIZE 64U
#define GFLUX_DEFAULT_PKEY 0U
#define GFLUX_DATA_PKEY 1U
#define GFLUX_NOTIFY_ATOMIC_BYTES (2U * sizeof(__u64))
#define GFLUX_NOTIFY_RESERVED_BYTES \
	(GFLUX_CACHE_LINE_SIZE - GFLUX_NOTIFY_ATOMIC_BYTES)

/*
 * One cache line shared by gflux-r0 and a pinned ring-3 vCPU. Atomic accesses
 * must use the ordering documented by gflux-r0/src/notify.rs; plain loads and
 * stores are not ABI compliant.
 */
struct gflux_notify_state {
	__u64 state;
	__u64 pending;
	__u8 reserved[GFLUX_NOTIFY_RESERVED_BYTES];
} __attribute__((aligned(GFLUX_CACHE_LINE_SIZE)));

_Static_assert(sizeof(struct gflux_notify_state) == GFLUX_CACHE_LINE_SIZE,
	       "gflux notification ABI must occupy one cache line");
_Static_assert(__alignof__(struct gflux_notify_state) == GFLUX_CACHE_LINE_SIZE,
	       "gflux notification ABI must be cache-line aligned");

#endif /* _UAPI_GFLUX_ABI_H */
