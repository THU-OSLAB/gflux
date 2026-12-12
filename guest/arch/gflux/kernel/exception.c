// SPDX-License-Identifier: GPL-2.0
/*
 * Application page faults. The switcher has already saved the application
 * frame; resolve the fault through the guest MM or deliver SIGSEGV/SIGBUS.
 */
#include <linux/kernel.h>
#include <linux/mm.h>
#include <linux/perf_event.h>
#include <linux/sched/signal.h>

#include <asm/switcher.h>
#include <asm/trap_pf.h>

/*
 * The linux host's shadow page table must learn about each resolved fault; the
 * uos application runs on its own page table, so there is nothing to publish.
 */
#if GFLUX_HOST_PUBLISHES
#include <asm/mmu.h>
#endif

/* Does the VMA permit the access that faulted? */
bool gflux_bad_area(struct vm_area_struct *vma, unsigned long error)
{
	if (error & X86_PF_WRITE)
		return !(vma->vm_flags & VM_WRITE) || (vma->vm_flags & VM_EXEC);
	if (error & X86_PF_INSTR)
		return !(vma->vm_flags & VM_EXEC);
	return !(vma->vm_flags & (VM_READ | VM_WRITE | VM_EXEC));
}

void gflux_user_page_fault(struct pt_regs *regs, unsigned long address,
			   unsigned long error, bool publish_slow)
{
	struct mm_struct *mm = current->mm;
	unsigned int flags = FAULT_FLAG_DEFAULT | FAULT_FLAG_USER;
	struct vm_area_struct *vma;
	vm_fault_t fault;
	int code = SEGV_MAPERR;

	if (error & X86_PF_WRITE)
		flags |= FAULT_FLAG_WRITE;
	if (error & X86_PF_INSTR)
		flags |= FAULT_FLAG_INSTRUCTION;
	perf_sw_event(PERF_COUNT_SW_PAGE_FAULTS, 1, regs, address);
retry:
	vma = lock_mm_and_find_vma(mm, address, regs);
	if (!vma)
		goto signal;
	if (gflux_bad_area(vma, error)) {
		mmap_read_unlock(mm);
		code = SEGV_ACCERR;
		goto signal;
	}
	fault = handle_mm_fault(vma, address, flags, regs);
	if (fault_signal_pending(fault, regs) || (fault & VM_FAULT_COMPLETED))
		return;
	if (fault & VM_FAULT_RETRY) {
		flags |= FAULT_FLAG_TRIED;
		goto retry;
	}
#if GFLUX_HOST_PUBLISHES
	if (!(fault & VM_FAULT_ERROR))
		gflux_publish_fault(vma, address, error, publish_slow);
#endif
	mmap_read_unlock(mm);
	if (fault & VM_FAULT_OOM) {
		pagefault_out_of_memory();
		return;
	}
	if (fault & (VM_FAULT_SIGBUS | VM_FAULT_HWPOISON | VM_FAULT_HWPOISON_LARGE)) {
		force_sig_fault(SIGBUS, BUS_ADRERR, (void __user *)address);
		return;
	}
	if (fault & VM_FAULT_SIGSEGV)
		goto signal;
	return;
signal:
	force_sig_fault(SIGSEGV, code, (void __user *)address);
}
