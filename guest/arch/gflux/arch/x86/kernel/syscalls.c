#include <asm/host_cpu.h>
// SPDX-License-Identifier: GPL-2.0
#define pr_fmt(fmt) "sys: " fmt

#include <linux/sched.h>
#include <linux/sched/mm.h>
#include <linux/entry-common.h>
#include <linux/linkage.h>
#include <linux/mm.h>
#include <linux/capability.h>
#include <linux/sched/signal.h>
#include <linux/security.h>
#include <linux/syscalls.h>
#include <linux/nospec.h>
#include <linux/mman.h>
#include <linux/mutex.h>
#include <linux/err.h>
#include <linux/string.h>
#include <linux/overflow.h>

#include <linux/perf_event.h>
#include <asm/mmu.h>
#include <asm/syscalls.h>
#include <asm/host_mm.h>
#include <asm/smp.h>
#include <asm/x86/current.h>
#include <asm/x86/syscall.h>
#include <asm/x86/processor.h>
#include <asm/x86/processor-flags.h>
#include <uapi/asm/flux_ops.h>

typedef long (*syscall_ptr_t)(long a1, ...);

#define FLUX_IOPORT_COUNT 65536UL

#define FLUX_MAP_FIXED_FLAGS (MAP_FIXED | MAP_FIXED_NOREPLACE)

/* The runtime header, call gates and return targets are guest-owned. Linux
 * mm syscalls must never split, remap or protect that interval.
 */
static __always_inline bool flux_runtime_reserved_range(unsigned long start,
						       unsigned long len)
{
	if (!len)
		return false;
	if (start < PAGE_SIZE)
		return true;
	if (start >= FLUX_RUNTIME_END)
		return false;

	return start >= FLUX_RODATA_ADDR || len > FLUX_RODATA_ADDR - start;
}

SYSCALL_DEFINE5(flux_perf_event_open,
		struct perf_event_attr __user *, attr_uptr,
		pid_t, pid, int, cpu, int, group_fd, unsigned long, flags)
{
	return -ENODEV;
}

SYSCALL_DEFINE2(flux_process_mrelease, int, pidfd, unsigned int, flags)
{
	return sys_process_mrelease(pidfd, flags);
}

asmlinkage long sys_flux_mmap(unsigned long addr, unsigned long len,
			     unsigned long prot, unsigned long flags,
			     unsigned long fd, unsigned long off);
asmlinkage long sys_flux_mprotect(unsigned long start, size_t len,
				 unsigned long prot);
asmlinkage long sys_flux_mremap(unsigned long addr, unsigned long old_len,
			       unsigned long new_len, unsigned long flags,
			       unsigned long new_addr);
#define __SYSCALL(nr, sym) [nr] = sym,
asmlinkage const void *syscall_table[] __read_mostly = {
#include <asm/syscalls_64.h>
};
static_assert(ARRAY_SIZE(syscall_table) == NR_syscalls);
#undef __SYSCALL

#define __SYSCALL(nr, sym) [nr] = #sym,
asmlinkage const char *syscall_names[] __read_mostly = {
#include <asm/syscalls_64.h>
};
#undef __SYSCALL

#ifdef CONFIG_X86_DEBUG_SYSCALL
#define dbg_sys(nr, a1, a2, a3, a4, a5, a6, ret)                               \
	pr_info("[%3ld][%14s](%llx,%llx,%llx,%llx,%llx,%llx)=%ld\n", (long)nr, \
		syscall_names[nr] + 4, (u64)(a1), (u64)(a2), (u64)(a3),        \
		(u64)(a4), (u64)(a5), (u64)(a6), (long)(ret));
#else
#define dbg_sys(nr, a1, a2, a3, a4, a5, a6, ret) \
	do {                                     \
	} while (0)
#endif

static __always_inline bool do_syscall_inst(struct pt_regs *regs, int nr)
{
	/*
	 * Convert negative numbers to very high and thus out of range
	 * numbers for comparisons.
	 */
	unsigned int unr = nr;
	syscall_ptr_t sys_fn;

	if (likely(unr < NR_syscalls)) {
		unr = array_index_nospec(unr, NR_syscalls);
		sys_fn = (syscall_ptr_t)syscall_table[unr];
		regs->ax = sys_fn(regs->di, regs->si, regs->dx,
				  regs->r10, regs->r8, regs->r9);
		return true;
	}
	return false;
}

static __always_inline bool do_syscall_func(struct pt_regs *regs, int nr)
{
	/*
	 * Convert negative numbers to very high and thus out of range
	 * numbers for comparisons.
	 */
	unsigned int unr = nr;
	syscall_ptr_t sys_fn;

	if (likely(unr < NR_syscalls)) {
		unr = array_index_nospec(unr, NR_syscalls);
		sys_fn = (syscall_ptr_t)syscall_table[unr];
		regs->ax = sys_fn(regs->si, regs->dx, regs->cx,
				  regs->r8, regs->r9, *(u64 *)regs->sp);
		return true;
	}
	return false;
}

static inline void syscall_prepare_regs(struct pt_regs *regs, long nr,
					bool call_entry)
{
	unsigned long return_ip;

	if (call_entry)
		current->thread.fsbase = rdfsbase();
	return_ip = *(u64 *)regs->sp;
	/* save regs pointer */
	current->thread.regs = regs;
	/* syscall must come from user mode; IRQ mask remains live across the CALL. */
	regs->umode = 1;
	/* save original rax */
	regs->orig_ax = regs->ax = nr;
	/* return address has been pushed on the stack */
	regs->irq_vector = 0;
	regs->ip = return_ip;
	regs->sp += sizeof(u64);
}

/**
 * syscall_entry_fast - very fast path for syscalls.
 */
asmlinkage long syscall_entry_fast(long nr, long a1, long a2, long a3, long a4,
				   long a5, long a6)
{
	unsigned long unr = nr;
	syscall_ptr_t sys_fn;
	long ret;
	unsigned long ti_work;
	struct pt_regs *regs = task_sys_regs(current);
	u64 exec_id = current->self_exec_id;

	syscall_prepare_regs(regs, nr, true);
	arch_enter_from_user_mode(NULL);
	instrumentation_begin();

#ifdef CONFIG_SECCOMP
	/*
	 * Flux's direct-call ABI can reach this entry with the derived syscall
	 * work bit missing after task creation. The seccomp mode is authoritative;
	 * restore its work bit before the generic entry code evaluates filters.
	 */
	if (unlikely(current->seccomp.mode != SECCOMP_MODE_DISABLED))
		set_syscall_work(SECCOMP);
#endif
	if (unlikely(current_thread_info()->syscall_work & SYSCALL_WORK_ENTER))
		nr = syscall_enter_from_user_mode_work(regs, nr);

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

	dbg_sys(unr, a1, a2, a3, a4, a5, a6, ret);

	instrumentation_end();
	/*
	 * Signal mask changes and sends can require delivery before returning.
	 * Use Linux's exit path for these calls, not a second fast signal handler.
	 * User IRQ handles asynchronous delivery and rescheduling as well.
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
	if (unlikely(ret == -EINTR ||
		     (unsigned long)ret + ERESTART_RESTARTBLOCK <=
		     ERESTART_RESTARTBLOCK - ERESTARTSYS ||
		     current->self_exec_id != exec_id ||
		     (ti_work & (_TIF_SIGPENDING | _TIF_NOTIFY_RESUME))))
		goto slow_exit;

	flux_restore_user_fpstate(ti_work);
	/*
	 * Host calls restore their captured TLS and task switches install this
	 * task's saved TLS before resuming the C call. No return context changed
	 * on this path, so a nonzero application FSBASE is already live. A zero
	 * FSBASE is the exception: __switch_to uses host TLS while C is running.
	 */
	if (unlikely(!current->thread.fsbase))
		wrfsbase(0);
	arch_exit_to_user_mode();
	return ret;

slow_exit:
	regs->ax = ret;
	syscall_exit_to_user_mode(regs);
	syscall_ret_to_user(regs);
	unreachable();
}

/**
 * syscall_entry_slow - slow path for syscalls with arguments
 * in the same registers as the `syscall` instruction.
 */
asmlinkage void syscall_entry_slow(struct pt_regs *regs, int nr)
{
	syscall_prepare_regs(regs, nr, true);
	enter_from_user_mode(regs);
	nr = syscall_enter_from_user_mode_work(regs, nr);
	instrumentation_begin();

	if (!do_syscall_inst(regs, nr) && nr != -1)
		regs->ax = sys_ni_syscall();
	dbg_sys(nr, regs->di, regs->si, regs->dx, regs->r10, regs->r8, regs->r9,
		regs->ax);

	instrumentation_end();
	syscall_exit_to_user_mode(regs);
	syscall_ret_to_user(regs);
}


/**
 * syscall_entry_env - slow path for syscalls called from Flux
 * Env.
 */
asmlinkage void syscall_entry_env(struct pt_regs *regs, int nr)
{
	struct pt_regs *old_regs = current->thread.regs;

	syscall_prepare_regs(regs, nr, false);
	enter_from_user_mode(regs);
	nr = syscall_enter_from_user_mode_work(regs, nr);
	instrumentation_begin();

	this_cpu_inc(tls_pcpu.env_syscall_depth);
	if (!do_syscall_func(regs, nr) && nr != -1)
		regs->ax = sys_ni_syscall();
	this_cpu_dec(tls_pcpu.env_syscall_depth);

	dbg_sys(nr, regs->si, regs->dx, regs->cx, regs->r8, regs->r9,
		*(u64 *)regs->sp, regs->ax);

	instrumentation_end();

	current->thread.regs = old_regs;


	/*
	 * Env syscalls return to Flux runtime C code, not directly to Flux
	 * userspace.  Running the full syscall_exit_to_user_mode() path here can
	 * deliver Flux signals on the runtime C stack saved in regs->sp, corrupting
	 * the host-side loader frame before we jump into the Flux program.  Bounce
	 * context tracking without processing pending user work; real signal
	 * delivery is deferred until an actual Flux-user return path.
	 */
	exit_to_user_mode();
	enter_from_user_mode(regs);
	syscall_ret_to_env(regs);
}

SYSCALL_DEFINE1(host_iopl, unsigned int, level)
{
	unsigned long old;
	long ret;

	if (level > 3)
		return -EINVAL;

	old = current->thread.iopl_emul;
	if (level > old) {
		if (!capable(CAP_SYS_RAWIO) ||
		    security_locked_down(LOCKDOWN_IOPORT))
			return -EPERM;
	}

	ret = flux_host_iopl(level);
	if (!ret)
		current->thread.iopl_emul = level;
	return ret;
}

SYSCALL_DEFINE3(host_ioperm, unsigned long, from, unsigned long, num, int,
		turn_on)
{
	if ((from + num <= from) || (from + num > FLUX_IOPORT_COUNT))
		return -EINVAL;

	if (turn_on &&
	    (!capable(CAP_SYS_RAWIO) ||
	     security_locked_down(LOCKDOWN_IOPORT)))
		return -EPERM;

	return flux_host_ioperm(from, num, turn_on);
}

SYSCALL_DEFINE3(flux_mprotect, unsigned long, start, size_t, len,
		unsigned long, prot)
{
	if (offset_in_page(start))
		return -EINVAL;
	if (flux_runtime_reserved_range(start, len))
		return start < PAGE_SIZE ? -ENOMEM : -EPERM;
	return sys_mprotect(start, len, prot);
}

SYSCALL_DEFINE2(flux_munmap, unsigned long, addr, size_t, len)
{
	if (flux_runtime_reserved_range(addr, len))
		return -EPERM;
	return vm_munmap(addr, len);
}

SYSCALL_DEFINE5(flux_mremap, unsigned long, addr, unsigned long, old_len,
		unsigned long, new_len, unsigned long, flags,
		unsigned long, new_addr)
{
	if (!PAGE_ALIGNED(addr))
		return -EINVAL;
	if (flux_runtime_reserved_range(addr, old_len) ||
	    ((flags & MREMAP_FIXED) &&
	     flux_runtime_reserved_range(new_addr, new_len)))
		return -EPERM;
	return sys_mremap(addr, old_len, new_len, flags, new_addr);
}

SYSCALL_DEFINE3(flux_madvise, unsigned long, start, size_t, len, int, behavior)
{
	if (!PAGE_ALIGNED(start))
		return -EINVAL;
	if (flux_runtime_reserved_range(start, len))
		return -EPERM;
	return sys_madvise(start, len, behavior);
}

SYSCALL_DEFINE1(flux_brk, unsigned long, brk)
{
	return sys_brk(brk);
}

long flux_sys_mmap(unsigned long addr, unsigned long len, unsigned long prot,
		   unsigned long flags, unsigned long fd, unsigned long off)
{
	unsigned int read_implies_exec = current->personality & READ_IMPLIES_EXEC;
	long ret;

	if (offset_in_page(off))
		return -EINVAL;
	if ((flags & FLUX_MAP_FIXED_FLAGS) &&
	    flux_runtime_reserved_range(addr, len))
		return -EPERM;
	/* Resolve effective executable permissions against the resulting VMA. */
	current->personality &= ~READ_IMPLIES_EXEC;
	ret = ksys_mmap_pgoff(addr, len, prot, flags, fd, off >> PAGE_SHIFT);
	current->personality |= read_implies_exec;
	return ret;
}

SYSCALL_DEFINE6(flux_mmap, unsigned long, addr, unsigned long, len,
		unsigned long, prot, unsigned long, flags,
		unsigned long, fd, unsigned long, off)
{
	return flux_sys_mmap(addr, len, prot, flags, fd, off);
}
