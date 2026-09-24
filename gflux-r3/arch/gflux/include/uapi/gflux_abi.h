/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _UAPI_GFLUX_ABI_H
#define _UAPI_GFLUX_ABI_H

#ifndef __ASSEMBLY__
#include <linux/types.h>
#endif

#define GFLUX_ABI_MAGIC 0x584c4647U
#define GFLUX_ABI_VERSION 1U
#define GFLUX_MAX_VCPUS 16U

#define GFLUX_NOTIFY_ENABLED (1ULL << 0)
#define GFLUX_NOTIFY_IN_HANDLER (1ULL << 1)
#define GFLUX_NOTIFY_KICK (1ULL << 2)

#define GFLUX_NOTIFY_VECTOR 0xf1U
#define GFLUX_NOTIFY_RETURN_VECTOR 0xf2
#define GFLUX_FAULT_RETURN_VECTOR 0xf3U
#define GFLUX_FAULT_SUCCESS_VECTOR 0xf4U
#define GFLUX_REGISTER_HANDLERS_VECTOR 0xf5U
#define GFLUX_MPK_APP_READY_VECTOR 0xf6U
#define GFLUX_SIDECAR_REQUEST_VECTOR 0xf7U
#define GFLUX_NOTIFY_POLL_VECTOR 0xf8U
#define GFLUX_R0_SYSCALL_TAG (1ULL << 63)
#define GFLUX_R0_SYSCALL_NOTIFY_SEND 0x100UL
#define GFLUX_GATE_SUCCESS 0L
#define GFLUX_GATE_PERMISSION_DENIED (-1L)
#define GFLUX_GATE_INVALID_ARGUMENT (-22L)
#define GFLUX_NOTIFICATION_BITS 64U

#define GFLUX_CACHE_LINE_SIZE 64U
#define GFLUX_KERNEL_PKEY 0U
#define GFLUX_APP_PKEY 1U
#define GFLUX_SHARED_PKEY 2U
#define GFLUX_DEFAULT_PKEY GFLUX_KERNEL_PKEY
#define GFLUX_DATA_PKEY GFLUX_APP_PKEY
#define GFLUX_KERNEL_PKRU 0U
#define GFLUX_APP_PKRU 0xffffffe3U
#define GFLUX_CONTROL_WORKER_READY 1U
#define GFLUX_UINTR_UIRRV_OFFSET 0U
#define GFLUX_UINTR_RIP_OFFSET 8U
#define GFLUX_UINTR_RFLAGS_OFFSET 16U
#define GFLUX_UINTR_RSP_OFFSET 24U
#define GFLUX_NOTIFY_ATOMIC_BYTES (2U * sizeof(__u64))
#define GFLUX_NOTIFY_RESERVED_BYTES \
	(GFLUX_CACHE_LINE_SIZE - GFLUX_NOTIFY_ATOMIC_BYTES)

/*
 * One cache line shared by gflux-r0 and a pinned ring-3 vCPU. Atomic accesses
 * must use the ordering documented by gflux-r0/src/notify.rs; plain loads and
 * stores are not ABI compliant.
 */
#ifndef __ASSEMBLY__
struct gflux_notify_state {
	__u64 state;
	__u64 pending;
	__u8 reserved[GFLUX_NOTIFY_RESERVED_BYTES];
} __attribute__((aligned(GFLUX_CACHE_LINE_SIZE)));

/* UIRRV followed by the three-word frame consumed by hardware UIRET. */
struct gflux_synthetic_uintr_frame {
	__u64 uirrv;
	__u64 rip;
	__u64 rflags;
	__u64 rsp;
};

struct gflux_control_request {
	__u32 opcode;
	__u32 instance;
	__u32 vcpu;
	__u32 reserved;
};

_Static_assert(sizeof(struct gflux_control_request) == 4U * sizeof(__u32),
	       "gflux sidecar request layout changed");

_Static_assert(sizeof(struct gflux_notify_state) == GFLUX_CACHE_LINE_SIZE,
	       "gflux notification ABI must occupy one cache line");
_Static_assert(__alignof__(struct gflux_notify_state) == GFLUX_CACHE_LINE_SIZE,
	       "gflux notification ABI must be cache-line aligned");
_Static_assert(sizeof(struct gflux_synthetic_uintr_frame) == 4U * sizeof(__u64),
	       "gflux synthetic UINTR frame layout changed");
_Static_assert(__builtin_offsetof(struct gflux_synthetic_uintr_frame, uirrv) ==
	       GFLUX_UINTR_UIRRV_OFFSET,
	       "UIRRV offset changed");
_Static_assert(__builtin_offsetof(struct gflux_synthetic_uintr_frame, rip) ==
	       GFLUX_UINTR_RIP_OFFSET,
	       "RIP offset changed");
_Static_assert(__builtin_offsetof(struct gflux_synthetic_uintr_frame, rflags) ==
	       GFLUX_UINTR_RFLAGS_OFFSET,
	       "RFLAGS offset changed");
_Static_assert(__builtin_offsetof(struct gflux_synthetic_uintr_frame, rsp) ==
	       GFLUX_UINTR_RSP_OFFSET,
	       "RSP offset changed");
#endif /* !__ASSEMBLY__ */
#endif /* _UAPI_GFLUX_ABI_H */
