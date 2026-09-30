/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_GFLUX_MM_PROBE_H
#define _ASM_GFLUX_MM_PROBE_H

#include <linux/types.h>

enum gflux_mm_phase {
	GFLUX_MM_PROTECT,
	GFLUX_MM_REWRITE_WAIT,
	GFLUX_MM_REWRITE_HELD,
	GFLUX_MM_R0_FENCE,
	GFLUX_MM_FORK_WAIT,
	GFLUX_MM_FORK_MMAP,
	GFLUX_MM_FORK_UACCESS,
	GFLUX_MM_FORK_REGISTER,
	GFLUX_MM_FORK_REWRITE,
	GFLUX_MM_FORK_RETURN,
	GFLUX_MM_FORK_RUNTIME,
	GFLUX_MM_FORK_PTE,
	GFLUX_MM_PARENT_EXEC_FAULT,
	GFLUX_MM_PARENT_WP_FAULT,
	GFLUX_MM_PARENT_OTHER_FAULT,
	GFLUX_MM_CHILD_EXEC_FAULT,
	GFLUX_MM_CHILD_WP_FAULT,
	GFLUX_MM_CHILD_OTHER_FAULT,
	GFLUX_MM_PARENT_PT_ALLOC,
	GFLUX_MM_PARENT_PT_LINK,
	GFLUX_MM_PARENT_PT_RELOCATE,
	GFLUX_MM_RUNTIME_LOCK,
	GFLUX_MM_RUNTIME_PAGE,
	GFLUX_MM_RUNTIME_VMA,
	GFLUX_MM_RUNTIME_PTE,
	GFLUX_MM_PARENT_FENCE,
	GFLUX_MM_DUP_FENCE,
	GFLUX_MM_DUP_PT_ALLOC,
	GFLUX_MM_DUP_PT_LINK,
	GFLUX_MM_DUP_VMA,
	GFLUX_MM_DUP_POLICY,
	GFLUX_MM_DUP_UFFD,
	GFLUX_MM_DUP_ANON,
	GFLUX_MM_DUP_FILE,
	GFLUX_MM_DUP_TREE,
	GFLUX_MM_DUP_PAGES,
	GFLUX_MM_PARENT_WP_ENTRY,
	GFLUX_MM_PARENT_WP_RESOLVE,
	GFLUX_MM_PARENT_WP_EXIT,
	GFLUX_MM_PARENT_WP_RETURN_R0,
	GFLUX_MM_PARENT_WP_RETURN_LOCAL,
	GFLUX_MM_PHASE_COUNT,
};

#ifdef CONFIG_GFLUX_MM_PROBE
#include <linux/compiler.h>

extern bool gflux_mm_probe_enabled;
static __always_inline u64 gflux_mm_probe_clock(void)
{
	u32 lo, hi;

	asm volatile("lfence; rdtsc; lfence" : "=a"(lo), "=d"(hi) : : "memory");
	return ((u64)hi << 32) | lo;
}
static __always_inline u64 gflux_mm_probe_begin(void)
{
	return READ_ONCE(gflux_mm_probe_enabled) ? gflux_mm_probe_clock() : 0;
}
void gflux_mm_probe_end(enum gflux_mm_phase phase, u64 start);
void gflux_mm_probe_fence_end(u64 stamp, unsigned long start, unsigned long end);
void gflux_mm_probe_fault_end(u64 stamp, bool user, unsigned long error);
u64 gflux_mm_probe_parent_begin(void);
void gflux_mm_probe_mmap_enter(void);
void gflux_mm_probe_mmap_leave(void);
void gflux_mm_probe_copy_pte(void);
void gflux_mm_probe_table_alloc(unsigned int level);
void gflux_mm_probe_table_link(unsigned int level, unsigned long address);
bool gflux_mm_probe_cow_selected(bool user, unsigned long error);
void gflux_mm_probe_return_arm(const void *regs);
void gflux_mm_probe_return_end(const void *regs, bool r0);
#else
static inline u64 gflux_mm_probe_begin(void) { return 0; }
static inline void gflux_mm_probe_end(enum gflux_mm_phase phase, u64 start) { }
static inline void gflux_mm_probe_fence_end(u64 stamp, unsigned long start, unsigned long end) { }
static inline void gflux_mm_probe_fault_end(u64 stamp, bool user, unsigned long error) { }
static inline u64 gflux_mm_probe_parent_begin(void) { return 0; }
static inline void gflux_mm_probe_mmap_enter(void) { }
static inline void gflux_mm_probe_mmap_leave(void) { }
static inline void gflux_mm_probe_copy_pte(void) { }
static inline void gflux_mm_probe_table_alloc(unsigned int level) { }
static inline void gflux_mm_probe_table_link(unsigned int level, unsigned long address) { }
static inline bool gflux_mm_probe_cow_selected(bool user, unsigned long error) { return false; }
static inline void gflux_mm_probe_return_arm(const void *regs) { }
static inline void gflux_mm_probe_return_end(const void *regs, bool r0) { }
#endif

#endif
