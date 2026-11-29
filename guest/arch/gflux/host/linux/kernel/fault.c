// SPDX-License-Identifier: GPL-2.0
/* Resolve guest kernel uaccess faults reported by the host signal handler. */
#include <linux/mm.h>
#include <linux/sched.h>
#include <asm/fault.h>
#include <asm/mmu.h>

bool gflux_resolve_user_fault(int *sigp, siginfo_t *si, unsigned long addr,
			     unsigned int flags)
{
	struct mm_struct *mm = current->mm;
	struct vm_area_struct *vma;
	bool pte_was_present;
	vm_fault_t fault;

	if (!gflux_user_alias_addr_valid(addr))
		return false;

	/* An existing PTE that already permits the access needs only an alias. */
	pte_was_present = gflux_user_pte_present(mm, addr);
	if (pte_was_present &&
	    (si->si_code == SEGV_MAPERR || si->si_code == SEGV_ACCERR) &&
	    gflux_repair_present_user_alias_atomic(mm, addr, flags))
		return true;

	vma = lock_mm_and_find_vma(mm, addr, NULL);
	if (!vma) {
		*sigp = si->si_signo = SIGSEGV;
		si->si_code = SEGV_MAPERR;
		si->si_addr = (void *)addr;
		return false;
	}

	/* The guest VMA decides whether the access is allowed. */
	if (!(vma->vm_flags & (VM_READ | VM_WRITE | VM_EXEC)) ||
	    ((flags & FAULT_FLAG_WRITE) && !(vma->vm_flags & VM_WRITE)) ||
	    ((flags & FAULT_FLAG_INSTRUCTION) && !(vma->vm_flags & VM_EXEC))) {
		mmap_read_unlock(mm);
		*sigp = si->si_signo = SIGSEGV;
		si->si_code = SEGV_ACCERR;
		si->si_addr = (void *)addr;
		return false;
	}

	fault = handle_mm_fault(vma, addr, flags, NULL);
	if (!(fault & (VM_FAULT_RETRY | VM_FAULT_COMPLETED))) {
		/* set_ptes() does not report failed host alias installation. */
		if (!(fault & VM_FAULT_ERROR)) {
			if (pte_was_present)
				gflux_ensure_alias(mm, addr);
			else if (vma_is_anonymous(vma))
				gflux_repair_present_user_alias_locked(mm, addr);
		}
		mmap_read_unlock(mm);
	}

	/* Pass on the guest MM's SIGBUS even if the host raised SIGSEGV. */
	if (fault & (VM_FAULT_SIGBUS | VM_FAULT_HWPOISON |
		     VM_FAULT_HWPOISON_LARGE)) {
		*sigp = si->si_signo = SIGBUS;
		si->si_code = fault & (VM_FAULT_HWPOISON | VM_FAULT_HWPOISON_LARGE) ?
			      BUS_MCEERR_AR : BUS_ADRERR;
		si->si_addr = (void *)addr;
		return false;
	}
	return !(fault & VM_FAULT_ERROR);
}
