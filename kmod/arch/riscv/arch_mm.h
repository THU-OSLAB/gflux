/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _FLUX_RISCV_ARCH_MM_H
#define _FLUX_RISCV_ARCH_MM_H

#include <asm/pgtable.h>
#include <asm/tlbflush.h>
#include <linux/mm.h>
#include <linux/mman.h>

#define FLUX_ARCH_PKEY_SHIFT 59
#ifdef CONFIG_RISCV_MPK
#define FLUX_ARCH_PKEY_MAX 3
#else
#define FLUX_ARCH_PKEY_MAX 0
#endif
#define FLUX_SWITCH_MM_SYMBOL "switch_mm"
#define FLUX_BRK_SYMBOL "__riscv_sys_brk"
/* Native syscall wrappers read argument zero from the saved entry value. */
#define flux_reg_arg0(regs) ((regs)->orig_a0)
static inline void flux_exec_args(struct pt_regs *r, unsigned long file,
				  unsigned long argv, unsigned long envp)
{
	r->a0 = file;
	r->orig_a0 = file; /* Native RISC-V syscall wrappers consume orig_a0. */
	r->a1 = argv;
	r->a2 = envp;
}

static inline unsigned int pte_flags_pkey(unsigned long value)
{
	return (value >> 59) & 3;
}

static inline pte_t pte_clear_flags(pte_t pte, unsigned long flags)
{
	return __pte(pte_val(pte) & ~flags);
}

static inline pte_t pte_set_flags(pte_t pte, unsigned long flags)
{
	return __pte(pte_val(pte) | flags);
}

void *flux_arch_tlb_flush_resolve(void);
static inline bool flux_arch_vdso_equal(struct mm_struct *a, struct mm_struct *b)
{
	return a->context.vdso == b->context.vdso;
}

static inline bool flux_arch_mm_context_equal(struct mm_struct *a,
					     struct mm_struct *b)
{
	if (!flux_arch_vdso_equal(a, b) || a->context.flags != b->context.flags ||
	    a->context.force_icache_flush != b->context.force_icache_flush)
		return false;
#ifdef CONFIG_RISCV_ISA_SUPM
	if (a->context.pmlen != b->context.pmlen)
		return false;
#endif
#ifdef CONFIG_RISCV_MPK
	if (a->context.pkey_allocation_map != b->context.pkey_allocation_map ||
	    a->context.mpk_private != b->context.mpk_private)
		return false;
#endif
	return true;
}

static inline pgprot_t flux_arch_alias_prot(bool writable, bool executable)
{
	pgprot_t prot;

	if (!writable)
		return executable ? PAGE_READ_EXEC : PAGE_READ;
	prot = executable ? PAGE_SHARED_EXEC : PAGE_SHARED;
	/*
	 * The PROT_NONE reservation cannot service native write/dirty faults.
	 * Rocket requires D before a store; Flux already authorized this write.
	 */
	return __pgprot(pgprot_val(prot) | _PAGE_DIRTY);
}

static inline void flux_arch_alias_sync(unsigned long address)
{
	local_flush_tlb_page(address);
}

static inline bool flux_arch_private_stack(unsigned long flags)
{
	return flags & MAP_STACK;
}

#endif
