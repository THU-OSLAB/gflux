/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
#ifndef _FLUX_UPF_MM_ABI_H
#define _FLUX_UPF_MM_ABI_H
#include <linux/types.h>

#define FLUX_UPF_MM_ABI 5U
#define FLUX_UPF_RETIRE_BATCH 16U
#define FLUX_UPF_ABI_PAGES 2U

struct flux_upf_layout {
	__u64 managed_start;
	__u64 managed_end;
	__u64 shared_start;
	__u64 shared_end;
	__u64 view_base;
	__u64 catalog_base;
	__u64 bootstrap_base;
	__u32 bootstrap_pages;
	__u32 runtime_key;
	__u32 user_key;
	__u32 resource_permissions;
	__u32 reserved;
};

/* One-time resource import; protected hardware-table aliases appear on demand. */
struct flux_upf_setup {
	__u32 abi;
	__u64 memory_start;
	__u64 memory_bytes;
	struct flux_upf_layout layout;
	__u64 hart_mask;
	__u64 abi_pte[FLUX_UPF_ABI_PAGES];
};

/* Root index identifies the software owner; Linux allocates the hardware root. */
struct flux_upf_root {
	__u32 abi;
	__u32 reserved;
	__u64 root_index;
};

struct flux_upf_retire {
	__s32 key;
	__u32 reserved;
	/* Byte offset of the completion word in the registered RAM. */
	__u64 ack_offset;
};

/*
 * Sent only at a real address-space switch. A first switch binds root_index;
 * retirement completes asynchronously after the final native active ref.
 */
struct flux_upf_switch {
	__u32 abi;
	__s32 to;
	__s32 from;
	__u32 count;
	__u64 root_index;
	/* Registered-RAM word set as soon as the native binding owns the root. */
	__u64 bound_offset;
	struct flux_upf_retire retire[FLUX_UPF_RETIRE_BATCH];
};

struct flux_upf_attach {
	__u64 handler;
	__u64 scratch;
	/* Native hart, independent of the Flux logical CPU numbering. */
	__u64 hart_bit;
};

/* The writable Flux page is a software mirror, never a hardware table. */
#define FLUX_UPF_TABLE_BIND 0U
#define FLUX_UPF_TABLE_UNLINK 1U
#define FLUX_UPF_TABLE_RELEASE 2U
#define FLUX_UPF_TABLE_DROP_ROOT 3U

struct flux_upf_table {
	__u32 abi;
	__u32 operation;
	__u64 root_index;
	__u64 index;
	__u64 address;
	__u32 level;
	__u32 reserved;
};
#endif
