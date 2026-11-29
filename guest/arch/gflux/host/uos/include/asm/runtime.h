/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_GFLUX_RUNTIME_H
#define _ASM_GFLUX_RUNTIME_H

#include <linux/types.h>
#include <linux/stddef.h>

#include <gflux/uos/abi.h>
#include <gflux/uos/return.h>
#include <gflux/uos/runtime.h>

struct page;
struct mm_struct;
int gflux_map_runtime(struct mm_struct *mm);
bool gflux_vdso_shared_page(const struct page *page);
bool gflux_runtime_exec_page(const struct page *page);
bool gflux_runtime_shared_page(struct mm_struct *mm, const struct page *page);
bool gflux_runtime_mapping_allowed(struct mm_struct *mm, const struct page *page, unsigned long addr);
int gflux_runtime_fork(struct mm_struct *oldmm, struct mm_struct *mm);

/* Application returns use per-mm mappings elsewhere. Keep this historical VMA
 * exclusion boundary explicit until its separate mapping policy is revised;
 * the interval after the one-page header is NOT a live return-stack layout.
 */
#define GFLUX_RUNTIME_RESERVED_END 0x183000UL

struct gflux_return_target {
	unsigned long ip;
	u8 reserved[56];
} __attribute__((__aligned__(64)));

enum { GFLUX_RUNTIME_RETURN_SLOTS = 8 };

/* The POP prefix excludes RIP and the privileged return-record metadata.
 * Separate cachelines keep threads in the same mm from sharing write lines.
 */
struct gflux_runtime_operands {
	u8 bytes[offsetof(struct gflux_return_context, ip)];
} __attribute__((__aligned__(64)));

/* Syscall-gate trampoline slots inside the runtime header page. */
#define GFLUX_GATE_SYSCALL_SLOTS 512
#define GFLUX_GATE_SIGRETURN_NOSTACK 0x220

/* Application-readable call gates, populated by guest in the Shared domain. */
struct gflux_rodata {
	void *syscall_fast;
	void *syscall;
	void *syscall_gate;
	void *syscall_sigreturn_nostack;
	struct gflux_return_target return_ip[GFLUX_MAX_HOST_CPUS];
	struct gflux_runtime_operands return_operands[GFLUX_RUNTIME_RETURN_SLOTS];
} __attribute__((__aligned__(4096)));

void gflux_runtime_return_target(unsigned int cpu, unsigned long ip);

#endif
