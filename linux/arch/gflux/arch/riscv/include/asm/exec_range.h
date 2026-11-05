/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_FLUX_RISCV_EXEC_RANGE_H
#define _ASM_FLUX_RISCV_EXEC_RANGE_H

#include <linux/types.h>

struct mm_struct;
struct flux_exec_range;

struct flux_exec_span {
	unsigned long start;
	unsigned long last;
};

/* Claim one or two inclusive intervals without holding mmap/PTE locks. */
struct flux_exec_range *
flux_exec_range_acquire(struct mm_struct *mm,
			const struct flux_exec_span *spans, unsigned int count);

/* The new interval must be contained in the original claim. */
void flux_exec_range_narrow(struct flux_exec_range *range, unsigned long start,
			    unsigned long last);

void flux_exec_range_prepare_mmap(struct flux_exec_range *range);

/* Called by arch_prepare_mmap after Linux selects the address, before population. */
void flux_exec_range_mmap_selected(unsigned long address, unsigned long bytes);

/* Publish the subset whose PTEs must survive reclaim during validation. */
void flux_exec_range_publish(struct flux_exec_range *range, unsigned long start,
			     unsigned long end);

void flux_exec_range_release(struct flux_exec_range *range);

/* Wait only for validation at address; recheck after every wakeup. */
bool flux_exec_range_wait(struct mm_struct *mm, unsigned long address);

int flux_exec_fork_begin(struct mm_struct *mm);

void flux_exec_fork_end(struct mm_struct *mm);

#endif
