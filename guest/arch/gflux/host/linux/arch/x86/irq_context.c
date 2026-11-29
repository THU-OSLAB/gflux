// SPDX-License-Identifier: GPL-2.0
#include <linux/kernel.h>
#include <linux/signal.h>
#include <asm/x86/signal_regs.h>
#include <asm/x86/uintr.h>
#include <asm/x86/processor-flags.h>
#include <flux/host_abi.h>

/* Called only after guest verifies that the task owns an idle IRQ stack.
 * Linux consumes uc once. The continuation retains only the task-owned copy.
 */
void flux_stage_posix_user_irq(struct ucontext *uc, unsigned long top,
			       unsigned long host_tls, u64 vector)
{
	struct sigcontext *sc = &uc->uc_mcontext;
	struct pt_regs *regs = (struct pt_regs *)top - 1;
	unsigned long sp = round_down((unsigned long)regs, 16UL) - sizeof(unsigned long);

	flux_regs_from_signal(regs, sc, true);
	regs->irq_vector = vector;
	*(unsigned long *)sp = 0;
	sc->sp = sp;
	sc->ip = (unsigned long)flux_posix_user_entry;
	sc->di = (unsigned long)regs;
	sc->si = host_tls;
	sc->flags &= ~X86_EFLAGS_DF;
	sigaddset(&uc->uc_sigmask, FLUX_WORKER_IRQ_SIGNAL);
	sigaddset(&uc->uc_sigmask, FLUX_WORKER_TIMER_SIGNAL);
}
