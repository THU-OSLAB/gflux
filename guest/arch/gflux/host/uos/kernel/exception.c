// SPDX-License-Identifier: GPL-2.0
/*
 * Guest-kernel exceptions and the uos exception-table types. Application page
 * faults are in kernel/exception.c.
 */
#include <linux/entry-common.h>
#include <linux/mm.h>
#include <linux/sched/signal.h>
#include <linux/uaccess.h>

#include <asm/extable.h>
#include <asm/processor.h>
#include <asm/ptrace.h>
#include <asm/switcher.h>
#include <asm/trap_pf.h>
#include <asm/trapnr.h>

/* I/O transfer: R8 := fault address, R9 := error, R10 := trap | BIT(63). */
#define EX_TYPE_GFLUX_IOPORT 22

bool gflux_host_ex_handler(int type, struct pt_regs *regs, int trapnr,
			   unsigned long error_code, unsigned long fault_addr)
{
	if (type != EX_TYPE_GFLUX_IOPORT)
		return false;
	regs->r8 = fault_addr;
	regs->r9 = error_code;
	regs->r10 = trapnr | (1UL << 63);
	return true;
}

/*
 * A guest-kernel fault. User accesses are the only expected source: resolve a
 * not-present/COW user page through the guest MM, otherwise let the exception
 * table hand the faulting instruction an error. Anything else is a kernel bug.
 *
 * The fault handler runs on the interrupted guest task's stack, with its
 * original virtual interrupt state. Only a faultable context may enter MM.
 */
static bool gflux_kernel_page_fault(struct pt_regs *regs,
				    unsigned long address, unsigned long error)
{
	struct mm_struct *mm = current->mm;
	unsigned int flags = FAULT_FLAG_DEFAULT;
	struct vm_area_struct *vma;
	vm_fault_t fault;

	if (faulthandler_disabled() || irqs_disabled() ||
	    !mm || address >= TASK_SIZE)
		return false;
	if (error & X86_PF_RSVD)
		panic("reserved-bit violation in gflux page table at %lx", address);
	if (error & X86_PF_WRITE)
		flags |= FAULT_FLAG_WRITE;
	if (error & X86_PF_INSTR)
		flags |= FAULT_FLAG_INSTRUCTION;
retry:
	vma = lock_mm_and_find_vma(mm, address, regs);
	if (!vma)
		return false;
	if (gflux_bad_area(vma, error)) {
		mmap_read_unlock(mm);
		return false;
	}
	fault = handle_mm_fault(vma, address, flags, regs);
	/* Both RETRY and COMPLETED have already dropped mmap_lock. */
	if (fault_signal_pending(fault, regs))
		return false;
	if (fault & VM_FAULT_COMPLETED)
		return true;
	if (fault & VM_FAULT_RETRY) {
		flags |= FAULT_FLAG_TRIED;
		goto retry;
	}
	mmap_read_unlock(mm);
	return !(fault & VM_FAULT_ERROR);
}

void gflux_kernel_exception(struct pt_regs *regs, unsigned long vector,
			    unsigned long error, unsigned long address,
			    unsigned long cookie)
{
	unsigned long flags = arch_local_save_flags();
	struct gflux_thread_state *state;
	long ret;

	if (!flags)
		regs->flags |= GFLUX_REGS_IRQ_DISABLED;
	if (!(vector == X86_TRAP_PF && gflux_kernel_page_fault(regs, address, error)) &&
	    !fixup_exception(regs, vector, error, address))
		panic("gflux kernel exception %lu at %lx (address %lx, error %lx)",
		      vector, (unsigned long)regs->ip, address, error);

	/* MM may have scheduled this task on another CPU. Only regs and the
	 * cookie survived on its stack; stage the fixup on the current CPU.
	 */
	arch_local_irq_disable();
	state = this_cpu_read(tls_pcpu.thread_state);
	memcpy(&state->frame, regs, sizeof(*regs));
	/* Restore the interrupted mask without dispatching events after staging. */
	this_cpu_write(tls_pcpu.irq_enabled, flags);
	asm volatile("syscall" : "=a" (ret)
		     : "0" ((unsigned long)GFLUX_HYPERCALL_KERNEL_RET), "D" (cookie)
		     : "rcx", "r11", "memory");
	panic("gflux kernel exception return rejected: %ld", ret);
}
