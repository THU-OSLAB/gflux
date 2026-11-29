// SPDX-License-Identifier: GPL-2.0
/* Native application syscall table, entry work and dispatch. */
#define pr_fmt(fmt) "sys: " fmt

#include <linux/entry-common.h>
#include <linux/err.h>
#include <linux/linkage.h>
#include <linux/nospec.h>
#include <linux/perf_event.h>
#include <linux/sched.h>
#include <linux/sched/task_stack.h>
#include <linux/string.h>
#include <linux/syscalls.h>

#include <asm/current.h>
#include <asm/fpu.h>
#include <asm/processor.h>
#include <asm/return.h>
#include <asm/syscall.h>
#include <asm/syscalls.h>
#include <asm/xol.h>

#include <uapi/gflux/rewrite.h>

SYSCALL_DEFINE5(gflux_perf_event_open,
		struct perf_event_attr __user *, attr_uptr,
		pid_t, pid, int, cpu, int, group_fd, unsigned long, flags)
{
	return -ENODEV;
}

#define __SYSCALL(nr, sym) [nr] = sym,
asmlinkage const void *syscall_table[] __read_mostly = {
#include <asm/syscalls_64.h>
};
static_assert(ARRAY_SIZE(syscall_table) == NR_syscalls);
#undef __SYSCALL

#ifdef CONFIG_X86_DEBUG_SYSCALL
#define __SYSCALL(nr, sym) [nr] = #sym,
static const char *const syscall_names[] = {
#include <asm/syscalls_64.h>
};
#undef __SYSCALL

static const char *syscall_name(long nr)
{
	/* Invalid numbers and unassigned table slots are valid ENOSYS paths. */
	if ((unsigned long)nr >= ARRAY_SIZE(syscall_names) || !syscall_names[nr])
		return "unknown";
	return syscall_names[nr] + 4; /* Strip the sys_ prefix. */
}

#define dbg_sys(nr, a1, a2, a3, a4, a5, a6, ret)                               \
	pr_info("[%3ld][%14s](%llx,%llx,%llx,%llx,%llx,%llx)=%ld\n", (long)nr, \
		syscall_name(nr), (u64)(a1), (u64)(a2), (u64)(a3),        \
		(u64)(a4), (u64)(a5), (u64)(a6), (long)(ret));
#else
#define dbg_sys(nr, a1, a2, a3, a4, a5, a6, ret) \
	do {                                     \
	} while (0)
#endif

static __always_inline bool do_syscall_inst(struct pt_regs *regs, int nr)
{
	unsigned long args[6];
	/*
	 * Convert negative numbers to very high and thus out of range
	 * numbers for comparisons.
	 */
	unsigned int unr = nr;
	syscall_ptr_t sys_fn;

	if (likely(unr < NR_syscalls)) {
		unr = array_index_nospec(unr, NR_syscalls);
		sys_fn = (syscall_ptr_t)syscall_table[unr];
		syscall_get_arguments(current, regs, args);
		regs->ax = sys_fn(args[0], args[1], args[2], args[3], args[4], args[5]);
		return true;
	}
	return false;
}

static __always_inline bool gflux_call_regs_equal(const struct pt_regs *a,
						 const struct pt_regs *b)
{
	static_assert(offsetof(struct pt_regs, flags) == 18 * sizeof(u64));
	/* All 18 register words, as in the byte comparison, without the
	 * generic memcmp byte loop. Flags and SP are checked separately.
	 */
	return !((a->r15 ^ b->r15) |
		 (a->r14 ^ b->r14) |
		 (a->r13 ^ b->r13) |
		 (a->r12 ^ b->r12) |
		 (a->bp ^ b->bp) |
		 (a->bx ^ b->bx) |
		 (a->r11 ^ b->r11) |
		 (a->r10 ^ b->r10) |
		 (a->r9 ^ b->r9) |
		 (a->r8 ^ b->r8) |
		 (a->cx ^ b->cx) |
		 (a->dx ^ b->dx) |
		 (a->si ^ b->si) |
		 (a->di ^ b->di) |
		 (a->ax ^ b->ax) |
		 (a->orig_ax ^ b->orig_ax) |
		 (a->uirrv ^ b->uirrv) |
		 (a->ip ^ b->ip));
}

static inline void syscall_prepare_regs(struct pt_regs *regs, long nr,
					bool rewritten)
{
	unsigned long return_ip;

	if (rewritten)
		current->thread.fsbase = rdfsbase();
	return_ip = *(u64 *)regs->sp;
	/* save regs pointer */
	current->thread.regs = regs;
	/* syscall must come from user mode; UIF remains live across the CALL. */
	regs->umode = 1;
	/* Keep the number separate from the default result. Entry work may
	 * skip dispatch with nr == -1 and optionally supply a traced result.
	 */
	regs->orig_ax = nr;
	regs->ax = -ENOSYS;
	/* return address has been pushed on the stack */
	if (rewritten)
		regs->uirrv = !!(return_ip & GFLUX_REWRITTEN_SYSCALL_TAG);
	regs->ip = rewritten ? return_ip & ~GFLUX_REWRITTEN_SYSCALL_TAG : return_ip;
	regs->sp += sizeof(u64);

	current->thread.call_fpu_discardable =
		(regs->flags & GFLUX_REGS_SYSCALL_C_ABI) && !regs->uirrv &&
		!current->ptrace && !(regs->flags & X86_EFLAGS_TF);
#ifdef CONFIG_GFLUX_MPK
	if (current->thread.xol && gflux_xol_pending())
		current->thread.call_fpu_discardable = false;
#endif

	/* Raw Linux syscalls preserve SIMD on both fast and slow entry. */
	if (rewritten && regs->uirrv) {
		save_xstate_full(task_xstate(current));
		set_thread_flag(TIF_NEED_FPU_LOAD);
	}
}

static void __noreturn syscall_return_work(struct pt_regs *regs)
{
	syscall_exit_to_user_mode(regs);
	syscall_ret_to_user(regs);
	unreachable();
}

/* Entered after register preparation and the user-to-kernel transition.
 * Argument accessors decode the entry ABI without changing the return frame.
 */
static void __noreturn syscall_dispatch_work(struct pt_regs *regs, int nr)
{
	nr = syscall_enter_from_user_mode_work(regs, nr);
	instrumentation_begin();
	if (!do_syscall_inst(regs, nr) && nr != -1)
		regs->ax = sys_ni_syscall();
	dbg_sys(nr, regs->di, regs->si, regs->dx, regs->r10, regs->r8, regs->r9,
		regs->ax);
	instrumentation_end();
	syscall_return_work(regs);
}

/**
 * syscall_entry_fast - very fast path for syscalls without entry work.
 */
asmlinkage long syscall_entry_fast(long nr, long a1, long a2, long a3, long a4,
				   long a5, long a6)
{
	unsigned int unr;
	syscall_ptr_t sys_fn;
	long ret;
	unsigned long ti_work;
	struct pt_regs *regs;
	u64 exec_id;

	/* Establish entry ownership before faultable task/frame preparation. */
	arch_enter_from_user_mode(NULL);
	regs = task_sys_regs(current);
	exec_id = current->self_exec_id;
	syscall_prepare_regs(regs, nr, true);
	/* Linux dispatch uses signed low 32 bits; orig_ax retains the complete
	 * input for ptrace, irrespective of whether entry work is pending.
	 */
	nr = syscall_get_nr(current, regs);
	instrumentation_begin();

#ifdef CONFIG_SECCOMP
	/*
	 * gFlux's direct-call ABI can reach this entry with the derived syscall
	 * work bit missing after task creation. The seccomp mode is authoritative;
	 * restore its work bit before the generic entry code evaluates filters.
	 */
	if (unlikely(current->seccomp.mode != SECCOMP_MODE_DISABLED))
		set_syscall_work(SECCOMP);
#endif
	if (unlikely(current_thread_info()->syscall_work & SYSCALL_WORK_ENTER)) {
		instrumentation_end();
		syscall_dispatch_work(regs, nr);
	}

	unr = nr;
	if (likely(unr < NR_syscalls)) {
		unr = array_index_nospec(unr, NR_syscalls);
		sys_fn = (syscall_ptr_t)syscall_table[unr];
		ret = sys_fn(a1, a2, a3, a4, a5, a6);
	} else if (nr == -1) {
		ret = regs->ax;
	} else {
		ret = sys_ni_syscall();
	}

	dbg_sys(nr, a1, a2, a3, a4, a5, a6, ret);

	instrumentation_end();
	/*
	 * Signal mask changes and sends can require delivery before returning.
	 * Use Linux's exit path for these calls, not a second fast signal handler.
	 * Delegated IRQs handle asynchronous delivery and rescheduling as well.
	 */
	switch (nr) {
	case -1: /* Entry work consumed the syscall, e.g. seccomp SIGSYS. */
	case __NR_rt_sigprocmask:
	case __NR_kill:
	case __NR_tkill:
	case __NR_tgkill:
	case __NR_rt_sigqueueinfo:
	case __NR_rt_tgsigqueueinfo:
	case __NR_pidfd_send_signal:
		goto slow_exit;
	}

	/*
	 * Interrupted calls must finish signal/restart work before returning,
	 * including temporary masks left by pselect/ppoll/epoll_pwait on EINTR.
	 * Locally generated signals (e.g. dnotify), exec and notify-resume
	 * (e.g. rseq) also require Linux to prepare the return context.
	 */
	ti_work = read_thread_flags();
	if (unlikely((current_thread_info()->syscall_work & SYSCALL_WORK_EXIT) ||
		     ret == -EINTR ||
		     (unsigned long)ret + ERESTART_RESTARTBLOCK <=
		     ERESTART_RESTARTBLOCK - ERESTARTSYS ||
		     current->self_exec_id != exec_id ||
		     (ti_work & EXIT_TO_USER_MODE_WORK)))
		goto slow_exit;

	gflux_restore_user_fpstate(ti_work);
	/*
	 * Task switches restore saved TLS before resuming this C call.
	 * Reassert a zero application FSBASE on the fast exit path as well.
	 */
	if (unlikely(!current->thread.fsbase))
		wrfsbase(0);
	arch_exit_to_user_mode();
	return ret;

slow_exit: {
	struct pt_regs original;
	unsigned long fsbase = current->thread.fsbase;
	bool call_return = (regs->flags & GFLUX_REGS_SYSCALL_C_ABI) &&
		!regs->uirrv && !(regs->flags & X86_EFLAGS_TF) && !current->ptrace;

#ifdef CONFIG_GFLUX_MPK
	call_return = call_return && (!current->thread.xol || !gflux_xol_pending());
#endif
	regs->ax = ret;
	if (call_return)
		original = *regs;
	/* Keep all Linux exit work. rseq and task work often leave the CALL
	 * continuation unchanged; such calls can use the existing ABI return.
	 * Signals, restarts and changed register/TLS state retain full restore.
	 */
	syscall_exit_to_user_mode(regs);
	if (call_return && !current->ptrace && current->self_exec_id == exec_id &&
	    current->thread.fsbase == fsbase &&
	    gflux_call_regs_equal(&original, regs) &&
	    !((original.flags ^ regs->flags) & ~GFLUX_REGS_EXIT_WORK) &&
	    original.sp == regs->sp)
		return ret;
	syscall_ret_to_user(regs);
	unreachable();
}
}

/**
 * syscall_entry_slow - slow path for syscalls with arguments
 * in the same registers as the `syscall` instruction.
 */
asmlinkage void syscall_entry_slow(struct pt_regs *regs, long nr)
{
	enter_from_user_mode(regs);
	syscall_prepare_regs(regs, nr, true);
	syscall_dispatch_work(regs, syscall_get_nr(current, regs));
}

/* Direct host and deferred XOL entries completed irqentry_enter() and saved SIMD. */
void __noreturn gflux_direct_syscall(struct pt_regs *interrupted)
{
	struct pt_regs *regs = task_sys_regs(current);
	long nr = interrupted->ax;

	memcpy(regs, interrupted, sizeof(*regs));
	current->thread.regs = regs;
	regs->orig_ax = nr;
	regs->ax = -ENOSYS;
	regs->uirrv = 1; /* Native two-byte syscall restart semantics. */
	regs->ip += 2;
	regs->cx = regs->ip;
	regs->r11 = regs->eflags;
#ifdef CONFIG_SECCOMP
	if (current->seccomp.mode != SECCOMP_MODE_DISABLED)
		set_syscall_work(SECCOMP);
#endif
	syscall_dispatch_work(regs, syscall_get_nr(current, regs));
}
