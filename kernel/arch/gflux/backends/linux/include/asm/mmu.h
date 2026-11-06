/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_FLUX_MMU_H
#define _ASM_FLUX_MMU_H

#ifndef __ASSEMBLY__
#include <linux/errno.h>
#include <linux/mutex.h>
#include <linux/seqlock.h>
#ifdef CONFIG_RISCV
#include <linux/rbtree.h>
#include <linux/spinlock.h>
#endif

struct mm_struct;
struct flux_upf_space;

typedef struct {
	int proc_key;
#ifdef CONFIG_GFLUX_UPF_MM
	struct flux_upf_space *upf;
#endif
#ifdef CONFIG_GFLUX_FORK_STATS
	u64 fork_copy_start;
#endif
	unsigned long vdso;
#ifdef CONFIG_RISCV
	/* Protects only the index; faulting byte scans run outside this lock. */
	spinlock_t exec_range_lock;
	struct rb_root exec_ranges;
#else
	/* Serializes executable-byte transactions across Linux MM calls. */
	struct mutex host_rewrite_mutex;
	/* Guards record storage, never application memory accesses. */
	struct mutex host_rewrite_state_mutex;
	/* Published only while an executable-byte transaction needs its PTEs. */
	seqlock_t host_rewrite_range_lock;
	unsigned long host_rewrite_start;
	unsigned long host_rewrite_end;
#endif
} mm_context_t;

#ifdef CONFIG_RISCV
#define INIT_MM_CONTEXT(name)                                       \
	.context.proc_key = 0,                                      \
	.context.exec_range_lock =                                  \
		__SPIN_LOCK_UNLOCKED(name.context.exec_range_lock), \
	.context.exec_ranges = RB_ROOT,
#else
#define INIT_MM_CONTEXT(name)                                               \
	.context.proc_key = 0,                                              \
	.context.host_rewrite_mutex =                                       \
		__MUTEX_INITIALIZER(name.context.host_rewrite_mutex),       \
	.context.host_rewrite_state_mutex =                                 \
		__MUTEX_INITIALIZER(name.context.host_rewrite_state_mutex), \
	.context.host_rewrite_range_lock =                                  \
		__SEQLOCK_UNLOCKED(name.context.host_rewrite_range_lock),
#endif

bool flux_user_alias_addr_valid(unsigned long addr);
bool flux_user_pte_present(struct mm_struct *mm, unsigned long addr);
bool flux_user_pte_uffd_wp(struct mm_struct *mm, unsigned long addr);
bool flux_repair_present_user_alias_atomic(struct mm_struct *mm,
					   unsigned long addr,
					   unsigned int flags);
bool flux_repair_present_user_alias_blocking(struct mm_struct *mm,
					     unsigned long addr);
/* Caller holds mmap_lock or the faulting VMA's read lock. */
bool flux_repair_present_user_alias_locked(struct mm_struct *mm,
					   unsigned long addr);
void flux_ensure_alias(struct mm_struct *mm, unsigned long addr);
int flux_ensure_kernel_vmalloc_alias(unsigned long addr, bool write);

#endif

#endif /* _ASM_FLUX_MMU_H */
