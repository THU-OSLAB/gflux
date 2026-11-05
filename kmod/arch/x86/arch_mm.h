/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _FLUX_X86_ARCH_MM_H
#define _FLUX_X86_ARCH_MM_H
#include <linux/mm.h>
#include <linux/mman.h>

#define FLUX_ARCH_PKEY_SHIFT _PAGE_BIT_PKEY_BIT0
#define FLUX_ARCH_PKEY_MAX 15
#define FLUX_SWITCH_MM_SYMBOL "switch_mm_irqs_off"
#define FLUX_BRK_SYMBOL "__x64_sys_brk"
#define flux_reg_arg0(regs) ((regs)->di)
static inline void flux_exec_args(struct pt_regs *r, unsigned long file,
				 unsigned long argv, unsigned long envp)
{
	r->di = file;
	r->si = argv;
	r->dx = envp;
}
static inline void *flux_arch_tlb_flush_resolve(void)
{
	return (void *)flux_lookup_symbol("flush_tlb_mm_range");
}
static inline bool flux_arch_vdso_equal(struct mm_struct *a, struct mm_struct *b)
{
	return a->context.vdso == b->context.vdso &&
	       a->context.vdso_image == b->context.vdso_image;
}

static inline bool flux_arch_mm_context_equal(struct mm_struct *a,
					     struct mm_struct *b)
{
	if (!flux_arch_vdso_equal(a, b) || a->context.flags != b->context.flags ||
	    atomic_read(&a->context.perf_rdpmc_allowed) ||
	    atomic_read(&b->context.perf_rdpmc_allowed))
		return false;
#ifdef CONFIG_MODIFY_LDT_SYSCALL
	if (a->context.ldt || b->context.ldt)
		return false;
#endif
#ifdef CONFIG_ADDRESS_MASKING
	if (a->context.lam_cr3_mask || b->context.lam_cr3_mask ||
	    a->context.untag_mask != b->context.untag_mask)
		return false;
#endif
#ifdef CONFIG_X86_INTEL_MEMORY_PROTECTION_KEYS
	if (a->context.pkey_allocation_map != b->context.pkey_allocation_map ||
	    a->context.execute_only_pkey != b->context.execute_only_pkey)
		return false;
#endif
	return true;
}

static inline pgprot_t flux_arch_alias_prot(bool writable, bool executable)
{
	if (writable)
		return executable ? PAGE_SHARED_EXEC : PAGE_SHARED;
	return executable ? PAGE_READONLY_EXEC : PAGE_READONLY;
}

static inline void flux_arch_alias_sync(unsigned long address)
{
	(void)address;
}

static inline bool flux_arch_private_stack(unsigned long flags)
{
	return false;
}

#endif
