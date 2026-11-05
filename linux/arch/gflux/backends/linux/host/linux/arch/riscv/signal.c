// SPDX-License-Identifier: GPL-2.0
#include "../../syscall.h"
#include <linux/entry-common.h>
#include <linux/interrupt.h>
#include <linux/sched/signal.h>
#include <linux/sched/task_stack.h>
#include <linux/uaccess.h>
#include <asm/extable.h>
#include <asm/fault.h>
#include <asm/host_ops.h>
#include <asm/processor.h>
#include <asm/signal.h>
#include <asm/uintr.h>
#include <uapi/asm/flux_ops.h>
#include <uapi/asm/ucontext.h>
#include <asm/mmu.h>
#include <asm/smp.h>
#include <asm/unistd.h>
#include <asm/irq_regs.h>
#include <asm/mpk_uaccess.h>
#include <flux/host/linux/arch/riscv/mpk.h>
#include <flux/host/linux/arch/riscv/gate.h>
#ifdef CONFIG_GFLUX_UPF_MM
#include <asm/exec_range.h>
#endif

void flux_arch_defer_fault_signal(void)
{
	set_thread_flag(TIF_SIGPENDING);
}

/* RV64 Linux sigcontext does not export scause. Decode only RV64GC stores. */
static unsigned int fault_flags(struct pt_regs *regs)
{
	u32 instruction = 0;
	u16 half;

	if (regs->badaddr >= regs->epc && regs->badaddr - regs->epc < 4)
		return FAULT_FLAG_INSTRUCTION;
	if (copy_from_kernel_nofault(&half, (void *)regs->epc, sizeof(half)))
		return 0;
	if ((half & 3) != 3) {
		/* C.FSD/C.SW/C.SD and their SP-relative forms are stores. */
		if (((half & 3) == 0 || (half & 3) == 2) && (half >> 13) >= 5)
			return FAULT_FLAG_WRITE;
		return 0;
	}
	if (copy_from_kernel_nofault(&instruction, (void *)regs->epc, 4))
		return 0;
	if ((instruction & 0x7f) == 0x23 || (instruction & 0x7f) == 0x27 ||
	    ((instruction & 0x7f) == 0x2f && (instruction >> 27) != 2))
		return FAULT_FLAG_WRITE;
	return 0;
}

/*
 * Native signal frames live on the host altstack. Move the interrupted context
 * to a Flux task stack before invoking MM code, which may sleep or migrate.
 * The caller returns 2 so the host authorizes this private continuation.
 */
static void redirect_fault(struct ucontext *uc, const struct pt_regs *saved,
			   const siginfo_t *si, int signal, unsigned int flags,
			   bool monitor, int captured_uif)
{
	unsigned long stack = monitor ? saved->sp :
					raw_cpu_read(tls_pcpu.uintr_stack_top);
	struct pt_regs *regs;
	unsigned long cookie = uc->uc_flags;

	regs = (struct pt_regs *)ALIGN_DOWN(stack - sizeof(*regs), 16);
	*regs = *saved;
	regs->fp = uc->uc_mcontext.sc_fpregs.d;
	regs->pkprev = monitor ? FLUX_MPK_KERNEL_PKRU : FLUX_MPK_APP_PKRU;
	regs->pkru = FLUX_MPK_KERNEL_PKRU;
	/* URET must preserve an outer synchronous user-trap callback. */
	regs->cause = (1UL << 63) | FLUX_UINTR_VECTOR_SIGNAL;
	regs->kind = FLUX_REG_IRQ;
	regs->status = captured_uif > 0 ? FLUX_USTATUS_UPIE : 0;
	if (cookie & MPK_SIGNAL_UFAULT)
		regs->status |= FLUX_USTATUS_UFAULT;
	regs->orig_a0 = -1;
	regs->entry_phase = flux_riscv_gate()->phase;
	regs->in_kernel = raw_cpu_read(tls_pcpu.in_kernel);
	regs->pending_signal = signal;
	regs->signal_code = si->si_code;
	regs->reserved = flags;
	uc->uc_mcontext.sc_regs.pc = (unsigned long)flux_riscv_fault_entry;
	uc->uc_mcontext.sc_regs.sp = (unsigned long)regs;
	uc->uc_mcontext.sc_regs.tp = flux_riscv_gate()->host_tp;
	uc->uc_mcontext.sc_regs.gp = flux_riscv_gate()->host_gp;
}

int flux_signal_handler(int signal, void *info, void *context,
			unsigned int unused, int cpu, int captured_uif)
{
	struct ucontext *uc = context;
	siginfo_t *si = info;
	struct pt_regs saved = { 0 };
	unsigned long address = (unsigned long)si->si_addr;
	unsigned long pc = uc->uc_mcontext.sc_regs.pc;
	unsigned long sp = uc->uc_mcontext.sc_regs.sp;
	unsigned long cookie = uc->uc_flags;
	bool monitor = cookie & MPK_SIGNAL_MONITOR;
	bool atomic = in_atomic() || pagefault_disabled();
	bool transition = monitor &&
			  flux_riscv_gate()->phase != FLUX_GATE_KERNEL;
	bool fault = (signal == SIGSEGV || signal == SIGBUS) && si->si_code > 0;
	bool synchronous = si->si_code > 0 &&
			   (fault || signal == SIGILL || signal == SIGFPE ||
			    signal == SIGTRAP);
	unsigned int cause = (cookie >> MPK_SIGNAL_CAUSE_SHIFT) & 255;
	unsigned int flags;
	bool on_stack;
	int ret = 1;

	/* Metadata failure is a broken host ABI, not an application signal. */
	if ((cookie & MPK_SIGNAL_MASK) != MPK_SIGNAL_TAG)
		panic("invalid native signal metadata: signal=%d pc=%lx flags=%lx",
		      signal, pc, cookie);
	if (flux_riscv_gate()->phase == FLUX_GATE_BOOT)
		panic("native signal before Flux CPU initialization: signal=%d pc=%lx",
		      signal, pc);

	memcpy(&saved.user, &uc->uc_mcontext.sc_regs, sizeof(saved.user));
	saved.badaddr = address;
	saved.umode = !monitor;
	/* MPK supplies scause; native Linux requires instruction decoding. */
	if (cause == 12)
		flags = FAULT_FLAG_INSTRUCTION;
	else if (cause == 15 || cause == 25)
		flags = FAULT_FLAG_WRITE;
	else
		flags = fault_flags(&saved);
	raw_cpu_inc(tls_pcpu.host_signal_depth);
	if (fault && current->mm &&
	    flux_repair_present_user_alias_atomic(current->mm, address, flags))
		goto out;
	if (fault && address >= VMALLOC_START && address < VMALLOC_END) {
		int err = flux_ensure_kernel_vmalloc_alias(
			address, flags & FAULT_FLAG_WRITE);
		if (!err || err == -EAGAIN)
			goto out;
	}
	on_stack = sp >= (unsigned long)task_stack_page(current) + PAGE_SIZE &&
		   sp < task_stack_top(current);
	/* Never enter a sleeping fault path from a nested or transitional frame. */
	if ((fault || (!monitor && synchronous)) && !transition && !atomic &&
	    current->mm && raw_cpu_read(tls_pcpu.host_signal_depth) == 1 &&
	    (!monitor || (captured_uif && on_stack))) {
		redirect_fault(uc, &saved, si, signal, flags, monitor,
			       captured_uif);
		ret = 2;
		goto out;
	}
	if (fault && monitor && fixup_exception(&saved, 0, flags, address)) {
		memcpy(&uc->uc_mcontext.sc_regs, &saved.user,
		       sizeof(saved.user));
		goto out;
	}
	if (synchronous && monitor)
		panic("unhandled RV64 host fault pc=%pS (%lx) address=%lx "
		      "signal=%d code=%d phase=%lu uie=%d sp=%lx atomic=%d",
		      (void *)pc, pc, address, signal, si->si_code,
		      flux_riscv_gate()->phase, captured_uif, sp, atomic);
	/* Match Flux's existing allocation-failure policy: retain the runtime. */
	if (flux_riscv_queue_host_signal(signal, si))
		pr_warn_ratelimited(
			"host signal queue full; dropped signal %d\n", signal);
out:
#ifdef CONFIG_GFLUX_RISCV_MPK
	if (ret == 2) {
		long error;

		/* Native Linux authorizes the private stack before rt_sigreturn. */
		error = host_syscall(__NR_ioctl,
				     flux_linux_riscv_gate()->mpk_fd,
				     MPK_IOC_SIGREDIRECT, 0, 0, 0, 0);
		if (error)
			panic("native signal redirect failed: signal=%d pc=%lx error=%ld",
			      signal, pc, error);
	}
#endif
	raw_cpu_dec(tls_pcpu.host_signal_depth);
	return ret;
}

void flux_riscv_fault(struct pt_regs *regs)
{
	struct flux_fault_context fault = {
		.address = regs->badaddr,
		.flags = regs->umode ? FAULT_FLAG_USER : 0,
		.regs = regs,
		.in_kernel = !regs->umode,
		.deferred = true,
		.interrupted_in_atomic = false,
	};
	int signal = regs->pending_signal;
	siginfo_t info;
	bool synchronous = (signal == SIGSEGV || signal == SIGBUS) &&
			   regs->signal_code > 0;

#ifdef CONFIG_GFLUX_UPF_MM
	/*
	 * Native traps already use the task-owned trap stack, so the resolver
	 * may sleep. Kernel atomic/uaccess failures retain exception fixup.
	  */
	fault.interrupted_in_atomic =
		!regs->umode &&
		(in_atomic() || !(regs->status & FLUX_USTATUS_UPIE));
#endif

	this_cpu_write(tls_pcpu.in_kernel, true);
	flux_riscv_gate()->phase = FLUX_GATE_KERNEL;
	memset(&info, 0, sizeof(info));
	info.si_signo = signal;
	info.si_code = regs->signal_code;
	info.si_addr = (void *)regs->badaddr;
	if (regs->umode) {
		current->thread.regs = regs;
		enter_from_user_mode(regs);
		flux_mpk_uaccess_enter();
	}
	if (!fault.interrupted_in_atomic)
		local_irq_enable();
	if (synchronous) {
		fault.flags |= regs->reserved;
#ifdef CONFIG_GFLUX_UPF_MM
		/* A native key fault needs validation completion, not page COW. */
		if (regs->umode && info.si_code == SEGV_PKUERR) {
			if (flux_exec_range_wait(current->mm, fault.address) ||
			    flux_repair_present_user_alias_atomic(
				    current->mm, fault.address, fault.flags))
				goto out;
			force_sig_fault(signal, info.si_code, info.si_addr);
			goto out;
		}
#endif
		if (flux_resolve_user_fault(&signal, &info, &fault))
			goto out;
		if (!regs->umode) {
			if (fixup_exception(regs, 0, fault.flags,
					    fault.address))
				return;
			panic("unhandled RV64 Flux fault pc=%lx address=%lx",
			      regs->epc, fault.address);
		}
		force_sig_fault(signal, info.si_code, info.si_addr);
	} else {
		if (regs->umode && regs->signal_code > 0)
			force_sig_fault(signal, regs->signal_code,
					(void *)regs->badaddr);
		else
			send_sig(signal, current, 1);
	}
out:
	if (regs->umode) {
		syscall_exit_to_user_mode(regs);
		flux_mpk_uaccess_exit();
	}
}
