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
int gflux_arch_mmap_check(unsigned long address, unsigned long length,
			  unsigned long flags);
#define arch_mmap_check gflux_arch_mmap_check
struct gflux_rewrite_state;

typedef struct {
	int proc_key;
	u64 aspace_handle;
	struct gflux_rewrite_state *rewrite_state;
	struct task_struct *rewrite_owner;
	struct mm_struct *exec_fork_source;
	bool exec_publish;
	struct srcu_struct *uaccess_srcu;
#ifdef CONFIG_GFLUX_FORK_STATS
	u64 fork_copy_start;
#endif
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
	.context.proc_key = 0, \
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
bool gflux_repair_present_user_alias_atomic(struct mm_struct *mm,
					   unsigned long addr, unsigned long err);
bool gflux_repair_present_user_alias_blocking(struct mm_struct *mm,
					     unsigned long addr);
void gflux_ensure_alias(struct mm_struct *mm, unsigned long addr);
int gflux_ensure_kernel_vmalloc_alias(unsigned long addr, bool write);

#endif

#endif /* _ASM_GFLUX_MMU_H */
