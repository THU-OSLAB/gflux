/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_FLUX_RISCV_UPF_H
#define _ASM_FLUX_RISCV_UPF_H

#include <linux/types.h>
#include <asm/page.h>
#include <asm/upf-tlb.h>
#include <flux/arch/riscv/upf.h>
#include <flux/arch/riscv/upf-mm.h>

struct mm_struct;
struct vm_area_struct;

/*
 * A protected native leaf behind a Flux software mirror. The owning mm and PTE lock keep the view
 * and data resources alive throughout an update in mm/upf_mmu.c. F remains
 * set even on empty slots, so managed faults continue to enter Flux.
 *
 * proc_key selects software TLB recipients. The active root records every
 * native hart which may retain its ASID. IRQs only consume the TLB mailbox;
 * they must not enter the PTE writer or leave hardware tickets outstanding.
 */
struct flux_upf_leaf {
	const unsigned long *pte;
	unsigned long address;
	int proc_key;
	bool shared;
};

/* Cold root/resource setup and teardown. */
void flux_upf_finish_bootstrap(void);

void flux_upf_bootmem_setup(unsigned long start, unsigned long bytes);

void flux_upf_attach_cpu(void);

void flux_upf_init_boot_tables(void);

int flux_upf_switch_space(struct mm_struct *mm, int to, int from);

struct page *flux_upf_alloc_table(struct mm_struct *, unsigned long,
				  unsigned int);

void flux_upf_free_table(struct page *, unsigned int);

void flux_upf_table_dtor(struct page *, unsigned int);

void flux_upf_sync_icache(void);

u64 flux_upf_active_harts(void);

/* Translate physical hart-ID bits to attached Flux logical CPU bits. */
unsigned long flux_upf_hart_cpus(u64 harts);

bool flux_upf_runtime_vma(struct vm_area_struct *vma);

/* Direct PTE maintenance. Callers retain the owning mm for the whole range. */
int flux_upf_rekey_range(unsigned long start, unsigned long nr,
			 unsigned int key);

void flux_upf_sync_leaf(const struct flux_upf_leaf *leaf);

void flux_upf_defer_leaf(const struct flux_upf_leaf *leaf);

pte_t flux_upf_get_and_clear_pte(struct mm_struct *mm, unsigned long address,
				 pte_t *pte);

/* IRQ, idle and shootdown-wait contexts: no allocation or PTE locks. */
void flux_upf_service_tlb(void);

#endif
