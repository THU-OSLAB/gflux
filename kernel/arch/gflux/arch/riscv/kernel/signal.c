// SPDX-License-Identifier: GPL-2.0
#include <linux/entry-common.h>
#include <linux/err.h>
#include <linux/sched/signal.h>
#include <linux/syscalls.h>
#include <linux/uaccess.h>
#include <asm/processor.h>
#include <uapi/asm/ucontext.h>
#include <uapi/asm/host_ops.h>
#include <uapi/asm/flux_ops.h>

struct rt_sigframe {
	siginfo_t info;
	struct ucontext uc;
};
int show_unhandled_signals = 1;

/* Validate the complete fixed RV64GC frame before changing the task image. */
static int restore_sigcontext(struct pt_regs *regs,
			      struct rt_sigframe __user *frame)
{
	struct user_regs_struct user;
	struct __riscv_d_ext_state fp;
	struct __riscv_ctx_hdr end;
	sigset_t set;
	u32 reserved;

	if (!access_ok(frame, sizeof(*frame)) ||
	    copy_from_user(&set, &frame->uc.uc_sigmask, sizeof(set)) ||
	    copy_from_user(&user, &frame->uc.uc_mcontext.sc_regs,
			   sizeof(user)) ||
	    copy_from_user(&fp, &frame->uc.uc_mcontext.sc_fpregs.d, sizeof(fp)))
		return -EFAULT;

	/* Vector state is not advertised. Only the ABI's terminating record fits. */
	if (get_user(reserved, &frame->uc.uc_mcontext.sc_extdesc.reserved) ||
	    copy_from_user(&end, &frame->uc.uc_mcontext.sc_extdesc.hdr,
			   sizeof(end)))
		return -EFAULT;
	if (reserved || end.magic != END_MAGIC || end.size != END_HDR_SIZE)
		return -EFAULT;
	if (restore_altstack(&frame->uc.uc_stack))
		return -EFAULT;

	set_current_blocked(&set);
	regs->user = user;
	regs->fp = fp;
	regs->fp.fcsr &= 0xff;
	return 0;
}

SYSCALL_DEFINE0(rt_sigreturn)
{
	struct pt_regs *regs = current_pt_regs();
	struct rt_sigframe __user *frame = (void *)regs->sp;

	current->restart_block.fn = do_no_restart_syscall;
	if ((unsigned long)frame & 15 || restore_sigcontext(regs, frame))
		goto badframe;

	/* Restored user registers no longer describe an interrupted syscall. */
	regs->cause = -1UL;
	regs->orig_a0 = -1UL;
	regs->kind = FLUX_REG_NATIVE;
	regs->pkru = FLUX_MPK_KERNEL_PKRU;
	regs->pkprev = FLUX_MPK_APP_PKRU;
	return regs->a0;

badframe:
	force_sig(SIGSEGV);
	return 0;
}

static struct rt_sigframe __user *get_sigframe(struct ksignal *signal,
					       struct pt_regs *regs)
{
	unsigned long sp = sigsp(regs->sp, signal);
	struct rt_sigframe __user *frame;
	bool nested_altstack = on_sig_stack(regs->sp);
	bool entering_altstack = (signal->ka.sa.sa_flags & SA_ONSTACK) &&
				 !sas_ss_flags(regs->sp);

	if (sp < sizeof(*frame))
		return ERR_PTR(-EFAULT);
	sp = round_down(sp - sizeof(*frame), 16);
	frame = (void *)sp;

	/* Reject overflow both when entering and when nesting on an altstack. */
	if ((nested_altstack || entering_altstack) && !__on_sig_stack(sp))
		return ERR_PTR(-EFAULT);
	if (!access_ok(frame, sizeof(*frame)))
		return ERR_PTR(-EFAULT);
	return frame;
}

static int setup_rt_frame(struct ksignal *signal, struct pt_regs *regs)
{
	struct rt_sigframe __user *frame = get_sigframe(signal, regs);
	struct ucontext uc;

	if (IS_ERR(frame))
		return PTR_ERR(frame);

	memset(&uc, 0, sizeof(uc));
	uc.uc_sigmask = *sigmask_to_save();
	uc.uc_mcontext.sc_regs = regs->user;
	uc.uc_mcontext.sc_fpregs.d = regs->fp;
	if (copy_siginfo_to_user(&frame->info, &signal->info) ||
	    copy_to_user(&frame->uc, &uc, sizeof(uc)) ||
	    __save_altstack(&frame->uc.uc_stack, regs->sp))
		return -EFAULT;

	/* Publish the handler continuation only after all user copies complete. */
	regs->sp = (unsigned long)frame;
	regs->ra = FLUX_RISCV_SIGRETURN_ADDR;
	regs->epc = (unsigned long)signal->ka.sa.sa_handler;
	regs->a0 = signal->sig;
	regs->a1 = (unsigned long)&frame->info;
	regs->a2 = (unsigned long)&frame->uc;
	return 0;
}

static void restart_user_syscall(struct pt_regs *regs)
{
	regs->a0 = regs->orig_a0;
	if (regs->kind == FLUX_REG_ECALL) {
		regs->epc -= FLUX_RISCV_ECALL_BYTES;
		return;
	}
	if (regs->kind == FLUX_REG_CCALL) {
		unsigned long number = regs->a7;

		/* Re-enter with the C ABI, preserving ra as the final continuation. */
		regs->a6 = regs->a5;
		regs->a5 = regs->a4;
		regs->a4 = regs->a3;
		regs->a3 = regs->a2;
		regs->a2 = regs->a1;
		regs->a1 = regs->a0;
		regs->a0 = number;
		regs->epc = (unsigned long)flux_syscall_fast;
	} else {
		regs->epc = (unsigned long)flux_syscall;
	}
}

void arch_do_signal_or_restart(struct pt_regs *regs)
{
	struct ksignal signal;
	bool syscall = (regs->kind == FLUX_REG_NATIVE ||
			regs->kind == FLUX_REG_CCALL ||
			regs->kind == FLUX_REG_ECALL) &&
		       regs->cause != -1UL;
	long result = regs->a0;

	if (get_signal(&signal)) {
		if (syscall) {
			if (result == -ERESTARTNOINTR ||
			    (result == -ERESTARTSYS &&
			     (signal.ka.sa.sa_flags & SA_RESTART))) {
				restart_user_syscall(regs);
			} else if (result == -ERESTARTSYS ||
				   result == -ERESTARTNOHAND ||
				   result == -ERESTART_RESTARTBLOCK) {
				regs->a0 = -EINTR;
			}
		}
		signal_setup_done(setup_rt_frame(&signal, regs), &signal, 0);
		return;
	}
	if (syscall &&
	    (result == -ERESTARTNOINTR || result == -ERESTARTSYS ||
	     result == -ERESTARTNOHAND || result == -ERESTART_RESTARTBLOCK)) {
		if (result == -ERESTART_RESTARTBLOCK)
			regs->a7 = __NR_restart_syscall;
		restart_user_syscall(regs);
	}
	restore_saved_sigmask();
}
