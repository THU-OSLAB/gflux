/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
#ifndef _UAPI_ASM_GFLUX_CONTEXT_H
#define _UAPI_ASM_GFLUX_CONTEXT_H

#define GFLUX_CONTEXT_VERSION 1
#define GFLUX_CPU_REGISTRATION_VERSION 1
#define GFLUX_CONTEXT_IRQ_ENABLED (1ULL << 0)
#define GFLUX_CONTEXT_IN_KERNEL (1ULL << 1)
/* host-owned CPU debug policy: RF has no instruction-breakpoint work here. */
#define GFLUX_CONTEXT_LOCAL_PF_RF_SAFE (1ULL << 2)
#define GFLUX_CONTEXT_RED_ZONE 128
#define GFLUX_NOTIFY_PKRU_OFFSET 32

/* Order matches the protected r0 trap frame, not Linux's pt_regs order. */
#define GFLUX_GPR_R15 0
#define GFLUX_GPR_R14 1
#define GFLUX_GPR_R13 2
#define GFLUX_GPR_R12 3
#define GFLUX_GPR_R11 4
#define GFLUX_GPR_R10 5
#define GFLUX_GPR_R9 6
#define GFLUX_GPR_R8 7
#define GFLUX_GPR_RDI 8
#define GFLUX_GPR_RSI 9
#define GFLUX_GPR_RBP 10
#define GFLUX_GPR_RBX 11
#define GFLUX_GPR_RDX 12
#define GFLUX_GPR_RCX 13
#define GFLUX_GPR_RAX 14
#define GFLUX_GPR_COUNT 15

#ifndef __ASSEMBLY__
#include <linux/types.h>
#include "return.h"

/* The first four words retain the synthetic UINTR entry layout. */
struct gflux_notification_frame {
	__u64 vector, ip, flags, sp;
	__u64 pkru, reserved;
};

struct gflux_context {
	__u64 version, size;
	__u64 gprs[GFLUX_GPR_COUNT];
	__u64 ip, flags, sp, fsbase, pkru;
	__u64 vector, address, error, software_flags;
} __attribute__((aligned(16)));

struct gflux_exception_registration {
	__u64 version, size, handler;
	__u64 stack_top_pointer, in_kernel_pointer;
	__u64 stack_bytes, top_gap, user_regs_bytes;
};

/* All per-CPU entry/return state is validated before any of it is installed. */
struct gflux_cpu_registration {
	__u64 version, size;
	__u64 notify_handler, notify_stack, notify_state, mpk;
	struct gflux_exception_registration exception;
	struct gflux_return_registration return_path;
};
_Static_assert(sizeof(struct gflux_cpu_registration) == 144, "CPU registration ABI");
_Static_assert(__builtin_offsetof(struct gflux_cpu_registration, exception) == 48, "exception offset");
_Static_assert(__builtin_offsetof(struct gflux_cpu_registration, return_path) == 112, "return offset");

_Static_assert(sizeof(struct gflux_context) == 208, "guest context size");
_Static_assert(__builtin_offsetof(struct gflux_context, gprs) == 16, "guest GPR offset");
_Static_assert(__builtin_offsetof(struct gflux_context, ip) == 136, "guest IP offset");
_Static_assert(__builtin_offsetof(struct gflux_context, software_flags) == 200, "guest flags offset");
_Static_assert(sizeof(struct gflux_exception_registration) == 64, "guest registration size");
_Static_assert(sizeof(struct gflux_notification_frame) == 48, "guest notification size");
_Static_assert(__builtin_offsetof(struct gflux_notification_frame, pkru) ==
	       GFLUX_NOTIFY_PKRU_OFFSET, "notification PKRU offset");
#endif
#endif
