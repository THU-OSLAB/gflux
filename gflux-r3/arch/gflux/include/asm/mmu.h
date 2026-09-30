/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_GFLUX_MMU_H
#define _ASM_GFLUX_MMU_H

#ifndef __ASSEMBLY__
#include <linux/errno.h>
#include <linux/mutex.h>
#include <linux/seqlock.h>

struct mm_struct;
struct task_struct;
struct srcu_struct;
struct ida;
struct page;
int gflux_arch_mmap_check(unsigned long address, unsigned long length,
			  unsigned long flags);
#define arch_mmap_check gflux_arch_mmap_check
struct gflux_rewrite_state;
struct gflux_exec_policy;

typedef struct {
	u64 aspace_handle;
	struct mutex return_mutex;
	struct ida *return_slots;
	/* App-visible dynamic return targets must never be shared across mms. */
	struct page *runtime_header;
	struct gflux_rewrite_state *rewrite_state;
	struct task_struct *rewrite_owner;
	struct mm_struct *exec_fork_source;
#ifdef CONFIG_GFLUX_MM_PROBE
	u64 fork_probe_start;
#endif
	const struct gflux_exec_policy *exec_publish;
	bool rewrite_quarantined;
	struct srcu_struct *uaccess_srcu;
	unsigned long vdso;
	/* Serializes executable-byte transactions across Linux MM calls. */
	struct mutex host_rewrite_mutex;
	/* Guards record storage, never application memory accesses. */
	struct mutex host_rewrite_state_mutex;
	/* Published only while an executable-byte transaction needs its PTEs. */
	seqlock_t host_rewrite_range_lock;
	unsigned long host_rewrite_start;
	unsigned long host_rewrite_end;
} mm_context_t;

#define INIT_MM_CONTEXT(name) \
	.context.host_rewrite_mutex = \
		__MUTEX_INITIALIZER(name.context.host_rewrite_mutex), \
	.context.host_rewrite_state_mutex = \
		__MUTEX_INITIALIZER(name.context.host_rewrite_state_mutex), \
	.context.host_rewrite_range_lock = \
		__SEQLOCK_UNLOCKED(name.context.host_rewrite_range_lock),

bool gflux_user_alias_addr_valid(unsigned long addr);
bool gflux_user_pte_present(struct mm_struct *mm, unsigned long addr);
bool gflux_user_pte_xol(struct mm_struct *mm, unsigned long addr);
bool gflux_user_pte_uffd_wp(struct mm_struct *mm, unsigned long addr);

#endif

#endif /* _ASM_GFLUX_MMU_H */
