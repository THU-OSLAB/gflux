// SPDX-License-Identifier: GPL-2.0
/*
 * Guest side of the host switcher.
 *
 * The guest kernel runs in the host process; an application runs on its own
 * page table and reaches the guest only through the host module's switcher.
 * Returning to the application stores its registers in this CPU's thread
 * state page and executes the RUN hypercall; when the application stops, the
 * switcher resumes the guest at gflux_kernel_entry with the page saying why
 * (system call, exception, or an interrupt) and holding its registers. Guest
 * events (timer, IPIs, queued host signals) arrive as bits in the same page;
 * the guest takes them when the application stops, when it halts, and when
 * it re-enables interrupts.
 */
#include <linux/entry-common.h>
#include <linux/hardirq.h>
#include <linux/irq.h>
#include <linux/mm.h>
#include <linux/sched/signal.h>
#include <linux/sched/task_stack.h>
#include <asm/fpu.h>
#include <asm/irq_regs.h>
#include <asm/syscall.h>
#include <asm/trapnr.h>
#include <asm/trap_pf.h>
#include <gflux/linux/switcher.h>
#include <asm/switcher.h>
#include "../mm.h"

union gflux_thread_page gflux_thread_pages[NR_CPUS] __page_aligned_bss;

static_assert(sizeof(struct pt_regs) == offsetof(struct gflux_user_frame, fsbase));

/* Bind a secondary CPU to its state page before it enables interrupts. */
void gflux_thread_state_attach(int cpu)
{
	this_cpu_write(tls_pcpu.thread_state, &gflux_thread_pages[cpu].state);
}

/* Register this CPU's state page from the host thread that serves the CPU. */
void gflux_thread_state_init(int cpu)
{
	struct gflux_thread_state *state = &gflux_thread_pages[cpu].state;

	state->cpu = cpu;
	state->kernel_entry = (unsigned long)gflux_kernel_entry;
	if (gflux_host_dev_call_mm(GFLUX_DEV_IO_THREAD_STATE, state))
		panic("cannot register the thread state of CPU %d", cpu);
}

static void gflux_post(int cpu, unsigned int vector)
{
	if (cpu == smp_processor_id())
		set_bit(vector, (unsigned long *)&this_cpu_read(tls_pcpu.thread_state)->pending);
	else if (gflux_host_dev_call_mm(GFLUX_DEV_IO_POST, ((u64)vector << 32) | cpu))
		panic("cannot post vector %u to CPU %d", vector, cpu);
}

void gflux_send_ipi(int cpu, int ipi)
{
	gflux_post(cpu, GFLUX_IRQ_VECTOR_IPI + ipi);
}

/* Queued host signals are drained by the SIGNAL vector on this CPU. */
void gflux_defer_signal_delivery(int cpu)
{
	gflux_post(cpu, GFLUX_IRQ_VECTOR_SIGNAL);
}

void gflux_timer_set(u64 ns)
{
	if (gflux_host_dev_call_mm(GFLUX_DEV_IO_TIMER, ns))
		panic("cannot arm the guest timer");
}

/* Run every pending guest vector as an interrupt of the context in regs. */
static void gflux_take_events(struct pt_regs *regs)
{
	struct gflux_thread_state *state = this_cpu_read(tls_pcpu.thread_state);
	unsigned long pending;

	while ((pending = xchg(&state->pending, 0))) {
		unsigned int vector;

		for_each_set_bit(vector, &pending, BITS_PER_LONG)
			gflux_dispatch_vector(regs, vector);
	}
}

/*
 * Interrupts re-enabled in the guest kernel with events pending: take them
 * here, as the hardware would at the next instruction boundary.
 */
static void gflux_irq_enable_pending(void)
{
	struct pt_regs regs = {};
	irqentry_state_t irq_state;

	regs.ip = _RET_IP_;
	regs.sp = current_stack_pointer;
	regs.flags = X86_EFLAGS_IF;
	this_cpu_write(tls_pcpu.irq_enabled, 0);
	/* Full interrupt entry: idle may still be outside RCU here. */
	irq_state = irqentry_enter(&regs);
	gflux_take_events(&regs);
	irqentry_exit(&regs, irq_state);
	this_cpu_write(tls_pcpu.irq_enabled, 1);
}

noinstr void gflux_relax_events(void)
{
	if (unlikely(this_cpu_read(tls_pcpu.irq_enabled) &&
		     READ_ONCE(this_cpu_read(tls_pcpu.thread_state)->pending)))
		gflux_irq_enable_pending();
}

noinstr unsigned long arch_local_save_flags(void)
{
	return this_cpu_read(tls_pcpu.irq_enabled);
}

noinstr void arch_local_irq_disable(void)
{
	this_cpu_write(tls_pcpu.irq_enabled, 0);
	barrier();
}

noinstr void arch_local_irq_enable(void)
{
	barrier();
	this_cpu_write(tls_pcpu.irq_enabled, 1);
	if (unlikely(READ_ONCE(this_cpu_read(tls_pcpu.thread_state)->pending)))
		gflux_irq_enable_pending();
}

void arch_cpu_idle(void)
{
	if (gflux_host_dev_call_mm(GFLUX_DEV_IO_HALT, 0))
		panic("guest CPU halt failed");
	raw_local_irq_enable();
}

void gflux_fpu_save(struct task_struct *task)
{
	if (!test_ti_thread_flag(task_thread_info(task), TIF_NEED_FPU_LOAD) &&
	    test_ti_thread_flag(task_thread_info(task), TIF_USER)) {
		save_xstate_full(task_xstate(task));
		set_ti_thread_flag(task_thread_info(task), TIF_NEED_FPU_LOAD);
	}
}

static bool gflux_bad_area(struct vm_area_struct *vma, unsigned long error)
{
	if (error & X86_PF_WRITE)
		return !(vma->vm_flags & VM_WRITE) || (vma->vm_flags & VM_EXEC);
	if (error & X86_PF_INSTR)
		return !(vma->vm_flags & VM_EXEC);
	return !(vma->vm_flags & (VM_READ | VM_WRITE | VM_EXEC));
}

static void gflux_user_page_fault(struct pt_regs *regs, unsigned long address,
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
	gflux_ensure_alias(mm, address);
	return;
signal:
	force_sig_fault(SIGSEGV, code, (void __user *)address);
}

static void gflux_user_trap(struct pt_regs *regs, unsigned long vector,
			    unsigned long error)
{
	void __user *ip = (void __user *)regs->ip;

	switch (vector) {
	case X86_TRAP_DE:
		force_sig_fault(SIGFPE, FPE_INTDIV, ip);
		break;
	case X86_TRAP_DB:
		force_sig_fault(SIGTRAP, TRAP_TRACE, ip);
		break;
	case X86_TRAP_BP:
		/* INT3 reports the address after the breakpoint. */
		force_sig_fault(SIGTRAP, SI_KERNEL, ip);
		break;
	case X86_TRAP_UD:
		force_sig_fault(SIGILL, ILL_ILLOPN, ip);
		break;
	case X86_TRAP_MF:
	case X86_TRAP_XF:
		force_sig_fault(SIGFPE, FPE_FLTINV, ip);
		break;
	case X86_TRAP_AC:
		force_sig_fault(SIGBUS, BUS_ADRALN, ip);
		break;
	case X86_TRAP_SS:
	case X86_TRAP_NP:
		force_sig(SIGBUS);
		break;
	default:
		force_sig(SIGSEGV);
		break;
	}
}

/* Save this CPU's acknowledgement before guest interrupts can migrate the task. */
static void gflux_record_publish_retries(const struct gflux_run_publish *run)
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
static bool gflux_publish_retry(unsigned long address)
{
	struct thread_struct *thread = &current->thread;
	unsigned int i;

	for (i = 0; i < thread->nr_publish_retries; i++) {
		struct gflux_pte_revoke_entry *e = &thread->publish_retries[i];

		if (address >= e->va && ((address - e->va) >> PAGE_SHIFT) < e->nr) {
			*e = thread->publish_retries[--thread->nr_publish_retries];
			return true;
		}
	}
	return false;
}

/*
 * Entered from gflux_kernel_entry on the task's kernel stack with regs at its
 * top. Handle why the application stopped, then return to it.
 */
asmlinkage __noreturn void gflux_user_exit(struct pt_regs *regs)
{
	struct gflux_thread_state *state = this_cpu_read(tls_pcpu.thread_state);

	/* Entering from the application disables interrupts, as a trap gate would. */
	this_cpu_write(tls_pcpu.irq_enabled, 0);
	memcpy(regs, &state->frame, sizeof(*regs));
	regs->umode = 1;
	current->thread.fsbase = state->frame.fsbase;
	current->thread.gsbase = state->frame.gsbase;
	current->thread.regs = regs;
	/*
	 * The FPU registers hold the application's state; gflux_fpu_save()
	 * stores it when guest code needs them.
	 */
	clear_thread_flag(TIF_NEED_FPU_LOAD);
	gflux_record_publish_retries(&state->publish);

	switch (state->exit) {
	case GFLUX_EXIT_SYSCALL:
		regs->orig_ax = regs->ax;
		gflux_user_syscall(regs);
		break;
	case GFLUX_EXIT_EXCEPTION: {
		unsigned long address = state->address;
		bool publish_slow = state->vector == X86_TRAP_PF &&
			gflux_publish_retry(address);

		irqentry_enter_from_user_mode(regs);
		local_irq_enable();
		if (state->vector == X86_TRAP_PF)
			gflux_user_page_fault(regs, address, state->error_code, publish_slow);
		else
			gflux_user_trap(regs, state->vector, state->error_code);
		local_irq_disable();
		irqentry_exit_to_user_mode(regs);
		break;
	}
	case GFLUX_EXIT_EVENT:
		irqentry_enter_from_user_mode(regs);
		gflux_take_events(regs);
		irqentry_exit_to_user_mode(regs);
		break;
	}
	syscall_ret_to_user(regs);
}

/* Resume the application of the current task with the registers in regs. */
__noreturn void syscall_ret_to_user(struct pt_regs *regs)
{
	struct gflux_thread_state *state = this_cpu_read(tls_pcpu.thread_state);
	struct gflux_run_publish *run = &current->thread.publish;

	/* Interrupts stay off until the application traps back. */
	this_cpu_write(tls_pcpu.irq_enabled, 0);
	gflux_restore_user_fpstate(read_thread_flags());
	memcpy(&state->frame, regs, sizeof(*regs));
	state->frame.fsbase = current->thread.fsbase;
	state->frame.gsbase = current->thread.gsbase;
	state->kernel_sp = this_cpu_read(tls_pcpu.stack_top) - sizeof(struct pt_regs);
	state->publish.retry = 0;
	if (run->count) {
		state->publish.proc_key = run->proc_key;
		state->publish.epoch = run->epoch;
		memcpy(state->publish.entries, run->entries, run->count * sizeof(run->entries[0]));
	}
	state->publish.count = run->count;
	run->count = 0;
	gflux_run_user(state);
}
