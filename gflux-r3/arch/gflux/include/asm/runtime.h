/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_GFLUX_RUNTIME_H
#define _ASM_GFLUX_RUNTIME_H

#include <linux/types.h>

#include <uapi/gflux/abi.h>

struct page;
struct mm_struct;
bool gflux_runtime_exec_page(const struct page *page);
bool gflux_runtime_shared_page(struct mm_struct *mm, const struct page *page);
bool gflux_runtime_mapping_allowed(struct mm_struct *mm, const struct page *page, unsigned long addr);
int gflux_runtime_prepare(struct mm_struct *mm);

#define GFLUX_RODATA_ADDR 0x100000
#define GFLUX_RODATA_HEADER_SIZE 4096

struct gflux_return_target {
	unsigned long ip;
	u8 reserved[56];
} __attribute__((__aligned__(64)));

/* Application-readable call gates, populated by R3 in the Shared domain. */
struct gflux_rodata {
	void *syscall_fast;
	void *syscall;
	void *syscall_rewrite;
	void *syscall_sigreturn_nostack;
	struct gflux_return_target return_ip[GFLUX_MAX_VCPUS];
} __attribute__((__aligned__(4096)));

void gflux_runtime_return_target(unsigned int cpu, unsigned long ip);

#endif
