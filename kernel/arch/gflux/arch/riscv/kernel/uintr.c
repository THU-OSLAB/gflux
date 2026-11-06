// SPDX-License-Identifier: GPL-2.0
#include <linux/irq.h>
#include <linux/interrupt.h>
#include <linux/entry-common.h>
#include <linux/sched/signal.h>
#include <asm/irq_regs.h>
#include <asm/host_ops.h>
#include <asm/syscalls.h>
#include <asm/unistd.h>
#include <asm/mpk_uaccess.h>
#include <linux/smp.h>
#include <linux/tick.h>
#include <asm/smp.h>
#include <asm/uintr.h>
#include <asm/signal.h>
#include <asm/exec_range.h>
#include <uapi/asm/flux_ops.h>
#ifdef CONFIG_GFLUX_UPF_MM
#include <asm/mmu.h>
#include <asm/csr.h>
#include <asm/pgtable.h>
#include <asm/upf.h>
#endif

void init_IRQ(void)
{
	/*
	 * No supervisor interrupt controller: UIPI delivers user trap vectors.
	 * The timer allocates its Linux IRQ descriptor in uintr_timer_init().
	 */
}

int flux_ipi_init(void)
{
	/* Receiver vectors are registered by flux_arch_init_ipi on each CPU. */
	return 0;
}

int arch_show_interrupts(struct seq_file *file, int precision)
{
	return 0;
}

void cpu_yield_to_irqs(void)
{
	cpu_relax();
}

void flux_riscv_ipi(int vector)
{
#ifdef CONFIG_SMP
	switch (vector) {
	case FLUX_IPI_RESCHED:
		scheduler_ipi();
		break;
	case FLUX_IPI_CALLFUNC:
		generic_smp_call_function_interrupt();
		break;
	case FLUX_IPI_TICKBC:
		tick_receive_broadcast();
		break;
	case FLUX_IPI_SHUTDOWN:
		flux_cpu_exit();
		break;
	case FLUX_IPI_TLB:
		/* The common IRQ entry consumes UPF mailboxes before dispatch. */
		break;
	}
#endif
}

#ifdef CONFIG_SMP
void arch_smp_send_reschedule(int cpu)
{
	flux_uintr_send_ipi(raw_smp_processor_id(), cpu, FLUX_IPI_RESCHED);
}

void arch_send_call_function_single_ipi(int cpu)
{
	flux_uintr_send_ipi(raw_smp_processor_id(), cpu, FLUX_IPI_CALLFUNC);
}

void arch_send_call_function_ipi_mask(const struct cpumask *mask)
{
	int cpu;

	for_each_cpu(cpu, mask)
		arch_send_call_function_single_ipi(cpu);
}

void flux_tick_broadcast(int cpu)
{
	flux_uintr_send_ipi(raw_smp_processor_id(), cpu, FLUX_IPI_TICKBC);
}

void flux_shutdown(int cpu)
{
	flux_uintr_send_ipi(raw_smp_processor_id(), cpu, FLUX_IPI_SHUTDOWN);
}
#endif

struct flux_uipi_pcpu flux_uipi[NR_CPUS] __read_mostly;

/* Synchronous user traps share the vector entry but are not Linux IRQs. */
static void handle_user_exception(struct pt_regs *regs)
{
	bool illegal = regs->cause == FLUX_RISCV_ACCESS_FAULT;
	bool retry = false;

	if (!regs->umode)
		panic("RV64 monitor exception %lx", regs->cause);

	current->thread.regs = regs;
	enter_from_user_mode(regs);
	local_irq_enable();
#ifdef CONFIG_GFLUX_UPF_MM
	if (regs->cause == FLUX_RISCV_LOAD_KEY_FAULT ||
	    regs->cause == FLUX_RISCV_STORE_KEY_FAULT) {
		struct mm_struct *mm = current->mm;
		unsigned int flags = regs->cause == FLUX_RISCV_STORE_KEY_FAULT ?
					     FAULT_FLAG_WRITE :
					     0;

		/* The validator may have finished before the trap reached this CPU. */
		retry = flux_exec_range_wait(mm, regs->badaddr) ||
			flux_repair_present_user_alias_atomic(mm, regs->badaddr,
							      flags);
	}
#endif
	if (!retry)
		force_sig_fault(illegal ? SIGILL : SIGSEGV,
				illegal ? ILL_ILLOPC : SEGV_ACCERR,
				(void *)(illegal ? regs->epc : regs->badaddr));
	syscall_exit_to_user_mode(regs);
	flux_mpk_uaccess_exit();
}

static void dispatch_vector(unsigned long vector)
{
	if (vector == 63)
		generic_handle_irq(uintr_timer_irq);
	else if (vector == FLUX_UINTR_VECTOR_SIGNAL)
		flux_riscv_deliver_host_signals();
	else if (vector >= FLUX_UINTR_VEC_IPI_BASE &&
		 vector < FLUX_UINTR_VEC_NR)
		flux_riscv_ipi(vector - FLUX_UINTR_VEC_IPI_BASE);
}

extern char flux_riscv_call_enter_begin[];
extern char flux_riscv_call_enter_end[];
extern char flux_riscv_call_decide_end[];
extern char flux_riscv_native_enter_begin[];
extern char flux_riscv_native_enter_end[];
extern char flux_riscv_call_return_begin[];
extern char flux_riscv_call_return_end[];

static bool in_call_range(unsigned long pc, char *begin, char *end)
{
	return pc >= (unsigned long)begin && pc < (unsigned long)end;
}

void flux_riscv_interrupt(struct pt_regs *regs)
{
	struct pt_regs *old;
	irqentry_state_t state;
	unsigned long vector = regs->cause & 63;
	bool call_entry = in_call_range(regs->epc, flux_riscv_call_enter_begin,
					flux_riscv_call_enter_end) ||
			  in_call_range(regs->epc,
					flux_riscv_native_enter_begin,
					flux_riscv_native_enter_end);
	bool call_return = in_call_range(regs->epc, flux_riscv_call_enter_end,
					 flux_riscv_call_decide_end) ||
			   in_call_range(regs->epc,
					 flux_riscv_call_return_begin,
					 flux_riscv_call_return_end);
	bool transition;
	bool user_transition;
	bool finish_call = false;

	/*
	 * CALL leaves UIE live. An IRQ in its assembly intervals must resume the
	 * partial transition on this CPU, rather than scheduling it as an app
	 * frame. No instruction decoding or fabricated exception is involved.
	 */
	if ((regs->cause >> 63) &&
	    (call_entry || call_return)
#ifdef CONFIG_GFLUX_RISCV_MPK
	    /* Executing monitor text does not grant monitor authority. */
	    && regs->pkprev == FLUX_MPK_KERNEL_PKRU
#endif
	) {
#ifndef CONFIG_GFLUX_RISCV_MPK
		/* Trusted mode has no hardware domain bit; pin the CALL transition. */
		regs->pkprev = FLUX_MPK_KERNEL_PKRU;
		regs->umode = 0;
#endif
		regs->entry_phase = call_entry ? FLUX_GATE_ENTER :
						 FLUX_GATE_RETURN;
	}
	transition = regs->pkprev == FLUX_MPK_KERNEL_PKRU &&
		     regs->entry_phase != FLUX_GATE_KERNEL;
	user_transition = transition && !regs->in_kernel;

	this_cpu_write(tls_pcpu.in_kernel, true);
#ifdef CONFIG_GFLUX_UPF_MM
	if (!(regs->cause >> 63))
		asm volatile("csrc %0, %1"
			     :
			     : "i"(FLUX_CSR_USTATUS), "r"(FLUX_USTATUS_UFAULT)
			     : "memory");
	if (regs->cause == EXC_SYSCALL && regs->umode) {
		extern void flux_riscv_syscall_native(struct pt_regs *);

		regs->kind = FLUX_REG_ECALL;
		regs->epc += FLUX_RISCV_ECALL_BYTES;
		flux_riscv_syscall_native(regs);
		return;
	}
	if (!(regs->cause >> 63) && (regs->cause == EXC_LOAD_PAGE_FAULT ||
				     regs->cause == EXC_STORE_PAGE_FAULT ||
				     regs->cause == EXC_INST_PAGE_FAULT)) {
		extern void flux_riscv_fault(struct pt_regs *);

		regs->pending_signal = SIGSEGV;
		regs->signal_code = SEGV_ACCERR;
		if (regs->cause == EXC_STORE_PAGE_FAULT)
			regs->reserved = FAULT_FLAG_WRITE;
		else if (regs->cause == EXC_INST_PAGE_FAULT)
			regs->reserved = FAULT_FLAG_INSTRUCTION;
		else
			regs->reserved = 0;
		/*
		 * Full task-owned registers and FP state are saved already. Linux
		 * may fault again during uaccess/signal setup; allow that nested
		 * entry, whose atomic/fixup rules are enforced by the MM resolver.
		  */
		if (regs->badaddr >= VMALLOC_START &&
		    regs->badaddr < VMALLOC_END &&
		    !flux_ensure_kernel_vmalloc_alias(
			    regs->badaddr, regs->cause == EXC_STORE_PAGE_FAULT))
			return;
		flux_riscv_fault(regs);
		return;
	}
#endif
	if (regs->umode)
		flux_mpk_uaccess_enter();
	if (!(regs->cause >> 63)) {
		handle_user_exception(regs);
		return;
	}
	if (regs->umode)
		current->thread.regs = regs;
	/*
	 * An IRQ can interrupt assembly before the gate has finished returning.
	 * Keep that frame on its CPU until entry.S restores TP/GP and the gate.
	 */
	if (transition)
		preempt_disable();
	if (user_transition)
		enter_from_user_mode(regs);
	old = set_irq_regs(regs);
	state = irqentry_enter(regs);
	irq_enter_rcu();
#ifdef CONFIG_GFLUX_UPF_MM
	flux_upf_service_tlb();
#endif
	dispatch_vector(vector);
	irq_exit_rcu();
	irqentry_exit(regs, state);
	set_irq_regs(old);
	if (regs->umode)
		flux_mpk_uaccess_exit();
	/* Late user work upgrades the pending C return to a full syscall exit. */
	if (transition && regs->entry_phase == FLUX_GATE_RETURN &&
	    (!call_return || regs->a1 == FLUX_CALL_RETURN) &&
	    ((read_thread_flags() & EXIT_TO_USER_MODE_WORK) ||
	     (READ_ONCE(current_thread_info()->syscall_work) &
	      SYSCALL_WORK_EXIT))) {
		struct pt_regs *call = task_pt_regs(current);

		/* Fast calls defer the status snapshot until a full exit needs it. */
		if (call->kind == FLUX_REG_CCALL_RAW)
			call->status = regs->status;
		regs->epc = (unsigned long)flux_riscv_finish_call;
		regs->sp = (unsigned long)task_pt_regs(current);
		regs->entry_phase = FLUX_GATE_KERNEL;
		regs->in_kernel = true;
		finish_call = true;
	}
	if (user_transition && !finish_call)
		exit_to_user_mode();
	if (transition)
		preempt_enable_no_resched();
}

void flux_uintr_send_ipi(int from, int to, int vector)
{
	flux_uintr_send_uvec(from, to, FLUX_UINTR_VEC_IPI_BASE + vector);
}

void flux_uintr_defer_signal_delivery(int cpu)
{
	flux_uintr_send_uvec(cpu, cpu, FLUX_UINTR_VECTOR_SIGNAL);
}
