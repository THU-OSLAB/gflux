/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
#ifndef _UAPI_ASM_RISCV_UINTR_H
#define _UAPI_ASM_RISCV_UINTR_H

#include <linux/ioctl.h>
#include <linux/types.h>

#define UINTR_IOCTL_ABI_VERSION 2U
#define UINTR_MAX_VECTORS 64U
#define UINTR_STATE_CSR 2U
#define UINTR_UC_UIE (1ULL << 48) /* trusted software signal-return state */
#define UINTR_CAP_SIGNAL_CONTEXT (1ULL << 4)
#define UINTR_CAP_TRUSTED_DOORBELL (1ULL << 3)
#define UINTR_CAP_WAIT (1ULL << 1)

struct uintr_caps {
	__u32 abi_version;
	__u32 max_vectors;
	__u32 max_targets;
	__u32 state_mode;
	__u64 features;
};

struct uintr_handler {
	__aligned_u64 address;
	__u32 flags;
	__u32 reserved;
};

struct uintr_wait {
	__u64 timeout_ns;
	__u32 flags;
	__u32 reserved;
};

#define UINTR_IOC_MAGIC 'U'
#define UINTR_IOC_GET_CAPS _IOR(UINTR_IOC_MAGIC, 0x40, struct uintr_caps)
#define UINTR_IOC_REGISTER_HANDLER \
	_IOW(UINTR_IOC_MAGIC, 0x41, struct uintr_handler)
#define UINTR_IOC_UNREGISTER_HANDLER _IO(UINTR_IOC_MAGIC, 0x42)
#define UINTR_IOC_WAIT _IOW(UINTR_IOC_MAGIC, 0x46, struct uintr_wait)

/* Optional stable entry record passed in a4 to native signal handlers. */
struct uintr_signal_context {
	__u64 scratch;
	__u64 reserved;
};
#define UINTR_IOC_SIGNAL_CONTEXT \
	_IOW(UINTR_IOC_MAGIC, 0x49, struct uintr_signal_context)

/* Trusted monitor mapping: hart-wide authority, not a per-receiver send key. */
#define UINTR_DOORBELL_HART_WIDE (1U << 0)
struct uintr_doorbell {
	__u32 tid;
	__u32 flags;
	__u64 hart;
	__u64 map_bytes;
	__u64 reserved;
};

#define UINTR_IOC_REGISTER_DOORBELL \
	_IOR(UINTR_IOC_MAGIC, 0x4a, struct uintr_doorbell)

#endif
