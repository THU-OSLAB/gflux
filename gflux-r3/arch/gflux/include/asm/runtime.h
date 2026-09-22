/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_GFLUX_RUNTIME_H
#define _ASM_GFLUX_RUNTIME_H

#include <linux/types.h>
struct page;
bool gflux_runtime_exec_page(const struct page *page);
bool gflux_runtime_shared_page(const struct page *page);
bool gflux_runtime_mapping_allowed(const struct page *page, unsigned long addr);

#define GFLUX_RODATA_ADDR 0x100000
#define GFLUX_RODATA_HEADER_SIZE 4096

/* Application-readable call gates, populated by R3 in the Shared domain. */
struct gflux_rodata {
	void *syscall_fast;
	void *syscall;
	void *syscall_rewrite;
	void *syscall_sigreturn_nostack;
} __attribute__((__aligned__(4096)));

#endif
