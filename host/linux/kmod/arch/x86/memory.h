/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _GFLUX_X86_MEMORY_H
#define _GFLUX_X86_MEMORY_H
#include <linux/mm.h>
#include <linux/mman.h>

#define GFLUX_SWITCH_MM_SYMBOL "switch_mm_irqs_off"
#define GFLUX_BRK_SYMBOL "__x64_sys_brk"
#define gflux_reg_arg0(regs) ((regs)->di)
static inline void gflux_exec_args(struct pt_regs *r, unsigned long file,
				 unsigned long argv, unsigned long envp)
{
	r->di = file;
	r->si = argv;
	r->dx = envp;
}
static inline bool gflux_arch_vdso_equal(struct mm_struct *a, struct mm_struct *b)
{
	return a->context.vdso == b->context.vdso &&
	       a->context.vdso_image == b->context.vdso_image;
}

static inline bool gflux_arch_mm_context_equal(struct mm_struct *a,
					     struct mm_struct *b)
{
	if (!gflux_arch_vdso_equal(a, b) || a->context.flags != b->context.flags ||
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
	return true;
}

static inline pgprot_t gflux_arch_alias_prot(bool writable, bool executable)
{
	if (writable)
		return executable ? PAGE_SHARED_EXEC : PAGE_SHARED;
	return executable ? PAGE_READONLY_EXEC : PAGE_READONLY;
}


#endif
