// SPDX-License-Identifier: GPL-2.0
/* Native faults run on the task stack; PTE publication completes in the MM hooks. */
#include <linux/mm.h>
#include <linux/sched.h>
#include <linux/sched/signal.h>
#include <asm/fault.h>
#include <asm/fault_stats.h>
#include <asm/mmu.h>

static bool access_allowed(struct vm_area_struct *vma, unsigned int flags)
{
	if (!(vma->vm_flags & (VM_READ | VM_WRITE | VM_EXEC)))
		return false;
	if ((flags & FAULT_FLAG_WRITE) && !(vma->vm_flags & VM_WRITE))
		return false;
	if ((flags & FAULT_FLAG_INSTRUCTION) && !(vma->vm_flags & VM_EXEC))
		return false;
	if (!(flags & (FAULT_FLAG_WRITE | FAULT_FLAG_INSTRUCTION)) &&
	    !(vma->vm_flags & (VM_READ | VM_WRITE)))
		return false;
	return true;
}

static void note_mm_fault(struct mm_struct *mm, unsigned long address,
			  unsigned int flags)
{
	if (!IS_ENABLED(CONFIG_GFLUX_FAULT_STATS))
		return;
	if (flux_user_pte_present(mm, address)) {
		flux_fault_note(flags & FAULT_FLAG_WRITE ?
					FLUX_FAULT_MM_PRESENT_WRITE :
					FLUX_FAULT_MM_PRESENT_OTHER);
	} else if (flags & FAULT_FLAG_INSTRUCTION) {
		flux_fault_note(FLUX_FAULT_MM_MISSING_EXEC);
	} else {
		flux_fault_note(flags & FAULT_FLAG_WRITE ?
					FLUX_FAULT_MM_MISSING_WRITE :
					FLUX_FAULT_MM_MISSING_READ);
	}
}

static bool fault_result(int *signal, siginfo_t *info, vm_fault_t fault,
			 unsigned long address, bool kernel)
{
	if (fault & VM_FAULT_OOM) {
		/* Kernel uaccess retains its exception-table fixup and return value. */
		if (kernel)
			return false;
		pagefault_out_of_memory();
		return true;
	}
	if (fault &
	    (VM_FAULT_SIGBUS | VM_FAULT_HWPOISON | VM_FAULT_HWPOISON_LARGE)) {
		*signal = info->si_signo = SIGBUS;
		info->si_code =
			fault & (VM_FAULT_HWPOISON | VM_FAULT_HWPOISON_LARGE) ?
				BUS_MCEERR_AR :
				BUS_ADRERR;
		info->si_addr = (void *)address;
		return false;
	}
	if (fault & (VM_FAULT_ERROR | VM_FAULT_SIGSEGV)) {
		flux_fault_note(FLUX_FAULT_RESOLVER_ERROR);
		*signal = info->si_signo = SIGSEGV;
		info->si_code = SEGV_ACCERR;
		info->si_addr = (void *)address;
		return false;
	}
	return true;
}

bool flux_resolve_user_fault(int *signal, siginfo_t *info,
			     const struct flux_fault_context *context)
{
	struct mm_struct *mm = current->mm;
	struct vm_area_struct *vma;
	unsigned long address = context->address;
	unsigned int flags = FAULT_FLAG_DEFAULT | context->flags;
	bool kernel = context->in_kernel;
	vm_fault_t fault;

	if (!mm || !context->regs || !flux_user_alias_addr_valid(address))
		return false;
	if (context->interrupted_in_atomic) {
		flux_fault_note(FLUX_FAULT_ATOMIC_GUARD);
		return false;
	}
	if (kernel)
		flags &= ~FAULT_FLAG_USER;
	else
		flags |= FAULT_FLAG_USER;
	/*
	 * Resolve ordinary faults with one VMA lookup and one MM page-table walk.
	 * Present-PTE races and stale local translations are repaired by the MM
	 * hooks under the existing PTE lock. Signal/atomic probes stay separate.
	 */

	if (!kernel) {
		vma = lock_vma_under_rcu(mm, address);
		if (vma) {
			if (access_allowed(vma, flags)) {
				note_mm_fault(mm, address, flags);
				fault = handle_mm_fault(
					vma, address,
					flags | FAULT_FLAG_VMA_LOCK,
					context->regs);
				if (!(fault &
				      (VM_FAULT_RETRY | VM_FAULT_COMPLETED)))
					vma_end_read(vma);
				if (!(fault & VM_FAULT_RETRY))
					return fault_result(signal, info, fault,
							    address, kernel);
				if (fault_signal_pending(fault, context->regs))
					return true;
			} else {
				vma_end_read(vma);
			}
		}
	}

	for (;;) {
		vma = lock_mm_and_find_vma(mm, address, context->regs);
		if (!vma) {
			flux_fault_note(FLUX_FAULT_VMA_MISSING);
			*signal = info->si_signo = SIGSEGV;
			info->si_code = SEGV_MAPERR;
			info->si_addr = (void *)address;
			return false;
		}
		if (!access_allowed(vma, flags)) {
			mmap_read_unlock(mm);
			flux_fault_note(FLUX_FAULT_VMA_DENIED);
			*signal = info->si_signo = SIGSEGV;
			info->si_code = SEGV_ACCERR;
			info->si_addr = (void *)address;
			return false;
		}
		note_mm_fault(mm, address, flags);
		fault = handle_mm_fault(vma, address, flags, context->regs);
		/* RETRY and COMPLETED transfer mmap-lock release to the MM core. */
		if (!(fault & (VM_FAULT_RETRY | VM_FAULT_COMPLETED)))
			mmap_read_unlock(mm);
		if (fault_signal_pending(fault, context->regs))
			return !kernel;
		if (!(fault & VM_FAULT_RETRY))
			return fault_result(signal, info, fault, address,
					    kernel);
		flux_fault_note(FLUX_FAULT_RESOLVER_RETRY);
		flags |= FAULT_FLAG_TRIED;
	}
}
