/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_FLUX_RISCV_UPF_TLB_H
#define _ASM_FLUX_RISCV_UPF_TLB_H

#include <linux/types.h>

/* Software bounds, not instruction fields or a hardware ticket-capacity ABI. */
#define FLUX_UPF_TLB_BATCH_PAGES 64U
#define FLUX_UPF_TLB_PIPELINE 4U
#define FLUX_UPF_TLB_FULL_THRESHOLD 16U

/*
 * Task-owned lazy updates never survive the outer leave/flush boundary. The
 * Linux caller retains old pages until that boundary or its gather flush.
 * Full address batches publish asynchronously; every token drains before task
 * or ASID changes, frame reuse, or return from the outer lazy region.
 */
struct flux_upf_tlb_batch {
	unsigned long addresses[FLUX_UPF_TLB_BATCH_PAGES];
	unsigned long tickets[FLUX_UPF_TLB_PIPELINE];
	unsigned int ticket_count;
	unsigned int ticket_head;
	int issuer_key;
	unsigned int count;
	unsigned int depth;
	int proc_key;
	bool shared;
};

void flux_upf_enter_lazy_mmu_mode(void);
void flux_upf_leave_lazy_mmu_mode(void);
void flux_upf_flush_lazy_mmu_mode(void);

#endif
