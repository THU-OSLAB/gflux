// SPDX-License-Identifier: GPL-2.0
/*
 * Host/linux half of the guest switcher: state-page registration, event
 * posting, halt, and the application page-fault publication that the host
 * module's shadow page table requires.
 */
#include <linux/entry-common.h>
#include <linux/hardirq.h>
#include <linux/irq.h>
#include <linux/mm.h>
#include <linux/sched/signal.h>
#include <linux/sched/task_stack.h>

#include <asm/fpu.h>
#include <asm/irq_regs.h>
#include <asm/switcher.h>
#include <asm/syscall.h>
#include <asm/trap_pf.h>
#include <asm/trapnr.h>

#include <gflux/linux/switcher.h>

#include <asm/host_dev.h>

void gflux_host_state_register(struct gflux_thread_state *state)
{
	if (gflux_host_dev_call_mm(GFLUX_DEV_IO_THREAD_STATE, (unsigned long)state))
		panic("cannot register the thread state of CPU %d",
		      (int)state->cpu);
}

void gflux_host_post(int cpu, unsigned int vector)
{
	if (cpu == smp_processor_id())
		set_bit(vector, (unsigned long *)&this_cpu_read(tls_pcpu.thread_state)->pending);
	else if (gflux_host_dev_call_mm(GFLUX_DEV_IO_POST, ((u64)vector << 32) | cpu))
		panic("cannot post vector %u to CPU %d", vector, cpu);
}

void gflux_host_halt(void)
{
	if (gflux_host_dev_call_mm(GFLUX_DEV_IO_HALT, 0))
		panic("guest CPU halt failed");
}

void gflux_timer_set(u64 ns)
{
	if (gflux_host_dev_call_mm(GFLUX_DEV_IO_TIMER, ns))
		panic("cannot arm the guest timer");
}

/* Queued host signals are drained by the SIGNAL vector on this CPU. */
void gflux_defer_signal_delivery(int cpu)
{
	gflux_host_post(cpu, GFLUX_IRQ_VECTOR_SIGNAL);
}

/*
 * Save this CPU's acknowledgement before guest interrupts can migrate the
 * task, then hand the application's publication batch to the module.
 */
void gflux_host_publish(struct gflux_thread_state *state)
{
	struct gflux_run_publish *run = &current->thread.publish;

	state->publish.retry = 0;
	if (run->count) {
		state->publish.aspace_id = run->aspace_id;
		state->publish.epoch = run->epoch;
		memcpy(state->publish.entries, run->entries,
		       run->count * sizeof(run->entries[0]));
	}
	state->publish.count = run->count;
	run->count = 0;
}

void gflux_record_publish_retries(const struct gflux_run_publish *run)
{
	struct thread_struct *thread = &current->thread;
	unsigned int i, nr = 0;

	if (!run->retry)
		return;
	for (i = 0; i < ARRAY_SIZE(run->entries); i++) {
		if (run->retry & BIT(i))
			thread->publish_retries[nr++] = (struct gflux_pte_revoke_entry) {
				.va = run->entries[i].va,
				.nr = run->entries[i].nr,
			};
	}
	thread->nr_publish_retries = nr;
}

/* Retry by resampling the current PTE, not by replaying the batch. */
bool gflux_host_publish_retry(unsigned long address)
{
	struct thread_struct *thread = &current->thread;
	unsigned int i;

	for (i = 0; i < thread->nr_publish_retries; i++) {
		struct gflux_pte_revoke_entry *entry = &thread->publish_retries[i];

		if (address >= entry->va &&
		    ((address - entry->va) >> PAGE_SHIFT) < entry->nr) {
			*entry = thread->publish_retries[--thread->nr_publish_retries];
			return true;
		}
	}
	return false;
}

static bool gflux_bad_area(struct vm_area_struct *vma, unsigned long error)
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
	if (!(fault & VM_FAULT_ERROR))
		gflux_publish_fault(vma, address, publish_slow);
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
