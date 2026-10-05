// SPDX-License-Identifier: GPL-2.0
/* CPU-owned committed return protocol; storage ownership lives in mm/return.c. */
#include <linux/percpu.h>
#include <linux/sched.h>

#include <asm/aspace.h>
#include <asm/ptrace.h>
#include <asm/return.h>
#include <asm/r0_call.h>
#include <asm/notify.h>
#include <asm/irq.h>
#include <asm/current.h>
#include <asm/mm_probe.h>
#include <asm/xol.h>

#include <uapi/gflux/mpk.h>
#include <uapi/gflux/context.h>

/*
 * Only the final, non-scheduling return sequence owns this CPU slot. A new
 * task invalidates it at switch time. R0 also checks the current task/root and
 * never upgrades an App-domain interruption to a kernel-domain continuation.
 */
DEFINE_PER_CPU_ALIGNED(struct gflux_return_context, gflux_return_record);
static DEFINE_PER_CPU(bool, gflux_return_rf_safe);

void gflux_register_return(void)
{
	long policy;
	struct gflux_return_registration config = {
		.record = (unsigned long)this_cpu_ptr(&gflux_return_record),
		.current_task = (unsigned long)&this_cpu_ptr(&tls_pcpu)->current_task,
		.start = (unsigned long)__gflux_return_committed,
		.end = (unsigned long)__gflux_return_end,
	};

	BUG_ON(gflux_r0_syscall1(GFLUX_R0_SYSCALL_RETURN_REGISTER, (unsigned long)&config));
	/* R0 owns DR7 and has no runtime hardware-breakpoint writer. Query its
	 * per-CPU boot policy once; an older R0's unknown operation remains slow.
	 */
	policy = gflux_r0_syscall1(GFLUX_R0_SYSCALL_RETURN_POLICY, 0);
	this_cpu_write(gflux_return_rf_safe,
		       policy >= 0 && (policy & GFLUX_RETURN_POLICY_RF_SAFE));
}

void gflux_return_invalidate(void)
{
	this_cpu_write(gflux_return_record.root, 0);
}

void __noreturn gflux_return_regs(const struct pt_regs *regs,
		unsigned long fsbase, unsigned int pkru, bool enable_irqs)
{
	struct gflux_return_context *record;
	unsigned long alias, variant;

	local_irq_disable();
	record = this_cpu_ptr(&gflux_return_record);
	BUG_ON(pkru != GFLUX_MPK_KERNEL_PKRU && pkru != GFLUX_MPK_APP_PKRU);
#define COPY_GPR(name, field) record->gprs[GFLUX_GPR_##name] = regs->field
	COPY_GPR(R15, r15); COPY_GPR(R14, r14); COPY_GPR(R13, r13); COPY_GPR(R12, r12);
	COPY_GPR(R11, r11); COPY_GPR(R10, r10); COPY_GPR(R9, r9); COPY_GPR(R8, r8);
	COPY_GPR(RDI, di); COPY_GPR(RSI, si); COPY_GPR(RBP, bp); COPY_GPR(RBX, bx);
	COPY_GPR(RDX, dx); COPY_GPR(RCX, cx); COPY_GPR(RAX, ax);
#undef COPY_GPR
	record->ip = regs->ip;
	record->flags = (regs->flags & GFLUX_RETURN_RFLAGS_MASK) | 0x202;
	if (unlikely(record->flags & X86_EFLAGS_RF)) {
		bool pending_xol = false;

#ifdef CONFIG_GFLUX_MPK
		pending_xol = current->thread.xol && gflux_xol_pending();
#endif
		record->flags = gflux_return_rf_flags(record->flags, user_mode(regs),
			this_cpu_read(gflux_return_rf_safe), current->ptrace,
			pending_xol);
	}
	record->sp = regs->sp;
	record->fsbase = fsbase;
	record->pkru = pkru;
	record->enabled = enable_irqs;
	record->task = (unsigned long)current;
	record->root = gflux_aspace_root();
	barrier();

	/* POPF cannot reproduce RF, and setting TF here would single-step the
	 * return trampoline. Keep exact debug/invalid-target semantics in R0.
	 */
	if ((record->flags & (X86_EFLAGS_TF | X86_EFLAGS_RF)) ||
		((long)(record->ip << 16) >> 16) != (long)record->ip ||
		((long)(record->sp << 16) >> 16) != (long)record->sp) {
		long error;

		gflux_mm_probe_return_end(regs, true);
		error = gflux_r0_syscall1(GFLUX_R0_SYSCALL_CONTEXT_RESUME, 0);
		panic("gflux context resume returned: %ld", error);
	}

	alias = (unsigned long)record;
	variant = 0;
#ifdef CONFIG_GFLUX_MPK
	if (pkru == GFLUX_MPK_APP_PKRU)
		alias = gflux_return_operands(record, &variant);
#endif
	gflux_mm_probe_return_end(regs, false);
	gflux_return_local(alias, pkru, fsbase,
		enable_irqs ? gflux_current_notify() : NULL, variant);
}

void __noreturn gflux_syscall_return(struct pt_regs *regs)
{
	gflux_return_regs(regs, current->thread.fsbase,
		IS_ENABLED(CONFIG_GFLUX_MPK) ? GFLUX_MPK_APP_PKRU : GFLUX_MPK_KERNEL_PKRU,
		true);
}
