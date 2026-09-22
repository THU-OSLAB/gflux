// SPDX-License-Identifier: GPL-2.0
/* r0 places both the snapshot and xstate storage on this Linux task's stack.
 * The stack and current->thread.regs remain owned by the task across sleep.
 */
#include <linux/entry-common.h>
#include <linux/kernel.h>
#include <linux/sched.h>
#include <linux/sched/task_stack.h>
#include <asm/exception.h>
#include <asm/context.h>
#include <asm/local_return.h>
#include <asm/xol.h>
#include <asm/x86/fpu.h>
#include <asm/x86/syscall.h>
#include <uapi/asm/gflux_boot.h>
#include <uapi/asm/mpk.h>
#include <uapi/asm/gflux_ops.h>

static atomic64_t fault_sync_count = ATOMIC64_INIT(0);

u64 gflux_fault_count(void)
{
	return atomic64_read(&fault_sync_count);
}

static long context_service(unsigned long operation, unsigned long first,
			    unsigned long second)
{
	long result = operation;
	asm volatile("int %3" : "+a"(result) : "D"(first), "S"(second),
		     "i"(GFLUX_SERVICE_VECTOR) : "memory", "cc");
	return result;
}

void gflux_register_exceptions(void)
{
	struct tls_pcpu *cpu = this_cpu_ptr(&tls_pcpu);
	struct gflux_exception_registration config = {
		.version = GFLUX_CONTEXT_VERSION, .size = sizeof(config),
		.handler = (unsigned long)gflux_exception_entry,
		.stack_top_pointer = (unsigned long)&cpu->stack_top,
		.in_kernel_pointer = (unsigned long)&cpu->in_kernel,
		.stack_bytes = THREAD_SIZE, .top_gap = PAGE_SIZE,
		.user_regs_bytes = sizeof(struct pt_regs),
	};
	long result = context_service(GFLUX_SERVICE_EXCEPTION_REGISTER,
				      (unsigned long)&config, 0);
	if (result)
		panic("guest exception registration failed: %ld", result);
}

static void context_to_regs(const struct gflux_context *context,
			    struct pt_regs *regs)
{
	memset(regs, 0, sizeof(*regs));
#define COPY_GPR(name, field) regs->field = context->gprs[GFLUX_GPR_##name]
	COPY_GPR(R15, r15); COPY_GPR(R14, r14); COPY_GPR(R13, r13); COPY_GPR(R12, r12);
	COPY_GPR(R11, r11); COPY_GPR(R10, r10); COPY_GPR(R9, r9); COPY_GPR(R8, r8);
	COPY_GPR(RDI, di); COPY_GPR(RSI, si); COPY_GPR(RBP, bp); COPY_GPR(RBX, bx);
	COPY_GPR(RDX, dx); COPY_GPR(RCX, cx); COPY_GPR(RAX, ax);
#undef COPY_GPR
	regs->ip = context->ip;
	regs->sp = context->sp;
	regs->flags = (context->flags & GFLUX_RETURN_RFLAGS_MASK) | GFLUX_REGS_R0_ENTRY;
	if (!(context->software_flags & GFLUX_CONTEXT_IRQ_ENABLED))
		regs->flags |= GFLUX_REGS_IRQ_DISABLED;
	regs->orig_ax = -1;
}

extern char __gflux_syscall_fast_end[], __gflux_syscall_rewrite_fast_end[];
extern void gflux_syscall_rewrite_fast(void);
#ifdef CONFIG_GFLUX_MPK
extern const char __gflux_mpk_bad_pkru[];
#endif

static bool context_return_instruction(unsigned long ip, unsigned long sp)
{
	return gflux_local_return_source(ip, sp) || gflux_syscall_on_user_return_path(ip) ||
		(ip >= (unsigned long)gflux_syscall_fast && ip < (unsigned long)__gflux_syscall_fast_end) ||
		(ip >= (unsigned long)gflux_syscall_rewrite_fast && ip < (unsigned long)__gflux_syscall_rewrite_fast_end);
}

asmlinkage __noreturn void gflux_exception_entry(struct gflux_context *context,
						    struct xregs_state *xstate)
{
	struct pt_regs regs, *old_regs = current->thread.regs;
	struct gflux_exception exception = {
		.vector = context->vector, .address = context->address, .error = context->error,
	};
#ifndef CONFIG_GFLUX_MPK
	bool on_stack = context->sp >= (unsigned long)task_stack_page(current) &&
		context->sp < task_stack_top(current);
#endif
	bool from_user, restore_in_kernel, bad_return, return_probe;
	bool irq_enabled = context->software_flags & GFLUX_CONTEXT_IRQ_ENABLED;
	unsigned long fsbase = context->fsbase;
	unsigned int pkru = context->pkru;
	irqentry_state_t irq_state;

	/* No SIMD instructions are emitted by this architecture's C compiler. */
	if (exception.vector == GFLUX_TRAP_PF)
		atomic64_inc(&fault_sync_count);
	memset(&xstate->header, 0, sizeof(xstate->header));
	save_xstate_full(xstate);
	wrfsbase(0);
	bad_return = gflux_local_return_fault(context);
	return_probe = gflux_local_return_probe(context);
	if (bad_return)
		exception.address = 0;
	context_to_regs(context, &regs);
#ifdef CONFIG_GFLUX_MPK
	/* RSP is application-controlled: stack placement is not domain proof. */
	from_user = (bad_return || !context_return_instruction(regs.ip, regs.sp)) &&
		pkru == GFLUX_MPK_APP_PKRU;
	/* A single-stepped App CALL may land at the first byte of a syscall
	 * gate. No gate instruction has executed yet: consume its task-owned
	 * XOL completion (including the CALL return-address fixup) as App work,
	 * before the audited transition-PC rule treats it as a kernel tail.
	 * Only exact entry PCs and captured App PKRU qualify; a middle-of-gate
	 * exception never gains authority from an application-selected RIP.
	 */
	if (pkru == GFLUX_MPK_APP_PKRU && exception.vector == GFLUX_TRAP_DB &&
	    gflux_xol_pending() &&
	    (regs.ip == (unsigned long)gflux_syscall_fast ||
	     regs.ip == (unsigned long)gflux_syscall_rewrite_fast))
		from_user = true;
	/* A rejected domain-gate entry is an application fault, even if the
	 * attempt reached WRPKRU before failing its immediate value/GS check.
	 * Never resume that application with the temporary kernel PKRU.
	 */
	if (regs.ip == (unsigned long)__gflux_mpk_bad_pkru) {
		from_user = true;
		pkru = GFLUX_MPK_APP_PKRU;
	}
#else
	from_user = !on_stack && !context_return_instruction(regs.ip, regs.sp) &&
		!(context->software_flags & GFLUX_CONTEXT_IN_KERNEL);
#endif
	regs.umode = from_user;
	restore_in_kernel = !from_user && !(context->software_flags & GFLUX_CONTEXT_IN_KERNEL);
	if (restore_in_kernel)
		this_cpu_write(tls_pcpu.in_kernel, true);
	if (from_user) {
		memcpy(task_xstate(current), xstate, gflux_xstate_copy_size);
		set_thread_flag(TIF_NEED_FPU_LOAD);
		current->thread.fsbase = fsbase;
	}
	current->thread.regs = &regs;
	irq_state = irqentry_enter(&regs);
	if (!from_user && irq_enabled)
		local_irq_enable();
	if (return_probe)
		gflux_local_return_probe_notify();
	else
		gflux_handle_exception(&regs, &exception);
	local_irq_disable();
	irqentry_exit(&regs, irq_state);
	current->thread.regs = old_regs;
	if (from_user) {
		fsbase = current->thread.fsbase;
	} else {
		if (restore_in_kernel)
			this_cpu_write(tls_pcpu.in_kernel, false);
		BUG_ON(restore_xstate(xstate));
	}
	gflux_return_regs(&regs, fsbase, pkru, from_user || irq_enabled);
}
