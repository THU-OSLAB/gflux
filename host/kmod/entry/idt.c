// SPDX-License-Identifier: GPL-2.0
/* Application roots share Linux's upper half except for the application IDT. */
#define pr_fmt(fmt) "gflux: " fmt
#include <linux/cpu.h>
#include <linux/mem_encrypt.h>
#include <linux/mm.h>
#include <linux/smp.h>
#include <linux/static_call.h>
#include <asm/cpu_entry_area.h>
#include <asm/desc.h>
#include <asm/pgtable.h>
#include <asm/tlbflush.h>
#include <asm/trapnr.h>
#include "frame.h"
#include "idt.h"
#include "symbols.h"

static pgd_t *gflux_kernel_pgd __ro_after_init;
static gate_desc gflux_switcher_idt[256] __aligned(PAGE_SIZE);

extern const char gflux_switcher_stubs[];

static void gate_set_offset(gate_desc *gate, unsigned long address)
{
	gate->offset_low = (u16)address;
	gate->offset_middle = (u16)(address >> 16);
	gate->offset_high = (u32)(address >> 32);
}

static bool gflux_host_gate_kept(int vector)
{
	return vector == X86_TRAP_NMI || vector == X86_TRAP_DB ||
	       vector == X86_TRAP_MC || vector == X86_TRAP_DF;
}

/*
 * Copy the host IDT and point every vector that can be raised under an
 * application root at its stub; each stub's patched direct jump enters the
 * host gate for ring 0 events and host IRQs.
 */
static int __init gflux_build_idt(struct desc_ptr *host_desc, gate_desc *idt)
{
	const gate_desc *host = (const gate_desc *)host_desc->address;
	unsigned long addr;
	int i;

	/* Every patched host gate jump is a five-byte near jump. */
	for (i = 0; i < 256; i++) {
		long displacement = gate_offset(&host[i]) -
			((unsigned long)gflux_switcher_stubs + i * SW_STUB_SIZE + SW_IRQ_TRAMP + 5);

		if (!gflux_host_gate_kept(i) && host[i].bits.p &&
		    displacement != (s32)displacement)
			return -ERANGE;
	}
	memcpy(idt, host, PAGE_SIZE);
	cpus_read_lock();
	for (i = 0; i < 256; i++) {
		if (gflux_host_gate_kept(i))
			continue;
		addr = (unsigned long)gflux_switcher_stubs + i * SW_STUB_SIZE;
		if (host[i].bits.p)
			arch_static_call_transform((void *)(addr + SW_IRQ_TRAMP), NULL,
						   (void *)gate_offset(&host[i]), true);
		gate_set_offset(&idt[i], addr);
		if (i != X86_TRAP_BP && i != X86_TRAP_OF)
			idt[i].bits.dpl = 0;
	}
	cpus_read_unlock();
	return 0;
}

/* PGD entry of the cloned CPU entry area path, for application roots. */
static unsigned long gflux_switcher_idt_entry;
static unsigned long *gflux_idt_tables[4];
static unsigned int gflux_idt_tables_nr;
static bool gflux_idt_global_was_set;

/*
 * Helpers for the cloned CPU entry area path. One cloned path replaces the
 * read-only IDT PTE with the switcher's page; every application root points its
 * CPU entry area PGD slot at this path. Sibling entries keep pointing at the
 * host's shared lower tables, like pgd_alloc() does for the kernel half.
 */
static int gflux_idt_clone_table(unsigned long *slot, unsigned long **table)
{
	unsigned long entry = *slot;
	unsigned long *copy;

	if (!(entry & _PAGE_PRESENT) || (entry & _PAGE_PSE))
		return -EINVAL;
	copy = (void *)__get_free_page(GFP_KERNEL);
	if (!copy)
		return -ENOMEM;
	memcpy(copy, __va(__sme_clr(entry & PTE_PFN_MASK)), PAGE_SIZE);
	gflux_idt_tables[gflux_idt_tables_nr++] = copy;
	*slot = __sme_pa(copy) | (entry & PTE_FLAGS_MASK);
	*table = copy;
	return 0;
}

static void gflux_idt_free_tables(void)
{
	while (gflux_idt_tables_nr)
		free_page((unsigned long)gflux_idt_tables[--gflux_idt_tables_nr]);
}

static void gflux_flush_tlb_all_ipi(void *unused)
{
	__flush_tlb_all();
}

/*
 * Clear or restore _PAGE_GLOBAL on the host's read-only IDT mapping. A global
 * translation would otherwise be shared by every PCID and hide the
 * per-application IDT.
 */
static bool gflux_host_idt_global(bool set)
{
	unsigned long va = CPU_ENTRY_AREA_RO_IDT;
	pgd_t *pgdp = pgd_offset_pgd(gflux_kernel_pgd, va);
	p4d_t *p4dp;
	pud_t *pudp;
	pmd_t *pmdp;
	pte_t *ptep;
	unsigned long old, v;

	if (pgd_none(*pgdp))
		return false;
	p4dp = p4d_offset(pgdp, va);
	if (p4d_none(*p4dp))
		return false;
	pudp = pud_offset(p4dp, va);
	if (pud_none(*pudp))
		return false;
	pmdp = pmd_offset(pudp, va);
	if (pmd_none(*pmdp) || pmd_leaf(*pmdp))
		return false;
	ptep = pte_offset_kernel(pmdp, va);
	old = pte_val(*ptep);
	v = set ? (old | _PAGE_GLOBAL) : (old & ~_PAGE_GLOBAL);
	if (v != old) {
		set_pte(ptep, __pte(v));
		on_each_cpu(gflux_flush_tlb_all_ipi, NULL, 1);
	}
	return old & _PAGE_GLOBAL;
}

/* The PTE page of the cloned path, with the switcher's IDT page in it. */
static int gflux_clone_idt_path(void)
{
	unsigned long va = CPU_ENTRY_AREA_RO_IDT;
	unsigned long *table, *leaf;
	int err;

	gflux_switcher_idt_entry = pgd_val(*pgd_offset_pgd(gflux_kernel_pgd, va));
	err = gflux_idt_clone_table(&gflux_switcher_idt_entry, &table);
	if (!err && pgtable_l5_enabled())
		err = gflux_idt_clone_table(&table[p4d_index(va)], &table);
	if (!err)
		err = gflux_idt_clone_table(&table[pud_index(va)], &table);
	if (!err)
		err = gflux_idt_clone_table(&table[pmd_index(va)], &table);
	if (err)
		return err;
	leaf = &table[pte_index(va)];
	if (!(*leaf & _PAGE_PRESENT))
		return -EINVAL;
	*leaf = __sme_set(slow_virt_to_phys(gflux_switcher_idt)) |
		(*leaf & PTE_FLAGS_MASK & ~_PAGE_GLOBAL);
	return 0;
}

void gflux_idt_exit(void)
{
	gflux_host_idt_global(gflux_idt_global_was_set);
	gflux_idt_free_tables();
}

int __init gflux_idt_init(void)
{
	struct mm_struct *kernel_mm = (void *)gflux_lookup_symbol("init_mm");
	struct desc_ptr host_desc, after;
	int cpu, err;

	if (!kernel_mm)
		return -ENOENT;
	gflux_kernel_pgd = kernel_mm->pgd;

	store_idt(&host_desc);
	if (!host_desc.address || host_desc.size != sizeof(gflux_switcher_idt) - 1) {
		pr_err("switcher requires an IDT-based host kernel (boot with fred=off)\n");
		return -EOPNOTSUPP;
	}

	/*
	 * The application IDT lives at the host's IDT address, so the host IDTR
	 * is left alone and the mapping only changes under an application CR3.
	 */
	if (host_desc.address != CPU_ENTRY_AREA_RO_IDT) {
		pr_err("switcher: host IDT is not at the CPU entry area\n");
		return -EOPNOTSUPP;
	}
	/* The IDT's PTE page is a snapshot. Intel perf can replace the BTS
	 * and PEBS buffer PTEs after boot. They must stay in shared tables.
	 */
	if (boot_cpu_data.x86_vendor == X86_VENDOR_INTEL &&
	    boot_cpu_has(X86_FEATURE_DS)) {
		for_each_possible_cpu(cpu) {
			unsigned long buffers = (unsigned long)
				&get_cpu_entry_area(cpu)->cpu_debug_buffers;

			if ((buffers & PMD_MASK) == (CPU_ENTRY_AREA_RO_IDT & PMD_MASK)) {
				pr_err("switcher: CPU %d debug buffers share the IDT PTE page\n",
				       cpu);
				return -EOPNOTSUPP;
			}
		}
	}
	err = gflux_build_idt(&host_desc, gflux_switcher_idt);
	if (err)
		return err;
	err = gflux_clone_idt_path();
	if (err) {
		gflux_idt_free_tables();
		return err;
	}
	gflux_idt_global_was_set = gflux_host_idt_global(false);
	/* Only the page tables change. Linux keeps its own IDTR. */
	store_idt(&after);
	if (WARN_ON_ONCE(after.address != host_desc.address || after.size != host_desc.size)) {
		gflux_idt_exit();
		return -EIO;
	}
	pr_info("switcher: application IDT selected by CR3\n");
	return 0;
}

void gflux_map_kernel_half(pgd_t *root)
{
	/* Like pgd_alloc(), share the host kernel's tables. The x86-64 kernel
	 * preallocates the vmalloc top-level slots at boot; changes below them
	 * are visible through both roots. Host memory hot-add into an unused
	 * kernel PGD slot is outside the supported host configuration.
	 */
	clone_pgd_range(root + PTRS_PER_PGD / 2,
			gflux_kernel_pgd + PTRS_PER_PGD / 2, PTRS_PER_PGD / 2);
	root[pgd_index(CPU_ENTRY_AREA_RO_IDT)] = native_make_pgd(gflux_switcher_idt_entry);
}
