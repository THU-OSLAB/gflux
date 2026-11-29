/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
#ifndef _UAPI_GFLUX_ABI_H
#define _UAPI_GFLUX_ABI_H
#include "syscall.h"
#include "notify.h"

#ifndef __ASSEMBLY__
#include <linux/types.h>
#endif

#define GFLUX_MAX_HOST_CPUS 16U
/* Existing host physical-address admission ceiling, including high PCI BARs. */
#define GFLUX_MAX_PHYS_BITS 46U

#define GFLUX_NOTIFY_ENABLED (1ULL << 0)
#define GFLUX_NOTIFY_IN_HANDLER (1ULL << 1)

#define GFLUX_HOST_SYSCALL_TAG (1ULL << 63)
#define GFLUX_GATE_SUCCESS 0L
#define GFLUX_GATE_PERMISSION_DENIED (-1L)
#define GFLUX_GATE_INVALID_ARGUMENT (-22L)

#define GFLUX_CACHE_LINE_SIZE 64U
#define GFLUX_IRQ_VECTOR_OFFSET 0U
#define GFLUX_IRQ_RIP_OFFSET 8U
#define GFLUX_IRQ_RFLAGS_OFFSET 16U
#define GFLUX_IRQ_RSP_OFFSET 24U
#define GFLUX_NOTIFY_ATOMIC_BYTES (2U * sizeof(__u64))
#define GFLUX_NOTIFY_RESERVED_BYTES \
	(GFLUX_CACHE_LINE_SIZE - GFLUX_NOTIFY_ATOMIC_BYTES)

/*
 * One cache line shared by host and a pinned guest_cpu. Atomic accesses
 * must use the ordering documented by host/uos/src/cpu/notify.rs; plain loads and
 * stores are not ABI compliant.
 */
#ifndef __ASSEMBLY__
struct gflux_notify_state {
	__u64 state;
	__u64 pending;
	__u8 reserved[GFLUX_NOTIFY_RESERVED_BYTES];
} __attribute__((aligned(GFLUX_CACHE_LINE_SIZE)));

/* Frame field order shared by the notification tail and the task context. */
struct gflux_synthetic_irq_frame {
	__u64 irq_vector;
	__u64 rip;
	__u64 rflags;
	__u64 rsp;
};

_Static_assert(sizeof(((struct gflux_notify_state *)0)->pending) * 8 == GFLUX_NOTIFY_BITS,
	       "notification capacity must match pending word");
_Static_assert(sizeof(struct gflux_notify_state) == GFLUX_CACHE_LINE_SIZE,
	       "gflux notification ABI must occupy one cache line");
_Static_assert(__alignof__(struct gflux_notify_state) == GFLUX_CACHE_LINE_SIZE,
	       "gflux notification ABI must be cache-line aligned");
_Static_assert(sizeof(struct gflux_synthetic_irq_frame) == 4U * sizeof(__u64),
	       "gflux synthetic IRQ frame layout changed");
_Static_assert(__builtin_offsetof(struct gflux_synthetic_irq_frame, irq_vector) ==
	       GFLUX_IRQ_VECTOR_OFFSET,
	       "irq vector offset changed");
_Static_assert(__builtin_offsetof(struct gflux_synthetic_irq_frame, rip) ==
	       GFLUX_IRQ_RIP_OFFSET,
	       "RIP offset changed");
_Static_assert(__builtin_offsetof(struct gflux_synthetic_irq_frame, rflags) ==
	       GFLUX_IRQ_RFLAGS_OFFSET,
	       "RFLAGS offset changed");
_Static_assert(__builtin_offsetof(struct gflux_synthetic_irq_frame, rsp) ==
	       GFLUX_IRQ_RSP_OFFSET,
	       "RSP offset changed");
#endif /* !__ASSEMBLY__ */
#endif /* _UAPI_GFLUX_ABI_H */
