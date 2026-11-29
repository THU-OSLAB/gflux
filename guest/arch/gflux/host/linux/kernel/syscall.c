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
#include <linux/mutex.h>
#include <linux/err.h>
#include <linux/string.h>

#include <linux/perf_event.h>
#include <asm/mmu.h>
#include <asm/syscalls.h>
#include <asm/host_mm.h>
#include <asm/smp.h>
#include <asm/current.h>
#include <asm/syscall.h>
#include <asm/processor.h>
#include <asm/processor-flags.h>

typedef long (*syscall_ptr_t)(long a1, ...);

#define GFLUX_IOPORT_COUNT 65536UL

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

/* A system call from the application; regs hold its registers. */
void gflux_user_syscall(struct pt_regs *regs)
{
	int nr = regs->orig_ax;

	nr = syscall_enter_from_user_mode(regs, nr);
	instrumentation_begin();
	if (!do_syscall_inst(regs, nr) && nr != -1)
		regs->ax = sys_ni_syscall();
	instrumentation_end();
	syscall_exit_to_user_mode(regs);
}

/**
 * syscall_entry_env - slow path for syscalls called from gflux
 * Env.
 */
asmlinkage void syscall_entry_env(struct pt_regs *regs, int nr)
{
	struct pt_regs *old_regs = current->thread.regs;

	/* The host called gflux_syscall_env(); its return address is on the stack. */
	current->thread.regs = regs;
	regs->umode = 1;
	regs->orig_ax = regs->ax = nr;
	regs->ip = *(u64 *)regs->sp;
	regs->sp += sizeof(u64);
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
	 * Env syscalls return to gflux runtime C code, not directly to gflux
	 * userspace.  Running the full syscall_exit_to_user_mode() path here can
	 * deliver gflux signals on the runtime C stack saved in regs->sp, corrupting
	 * the host-side loader frame before we jump into the gflux program.  Bounce
	 * context tracking without processing pending user work; real signal
	 * delivery is deferred until an actual gflux-user return path.
	 */
	exit_to_user_mode();
	enter_from_user_mode(regs);
	syscall_ret_to_env(regs);
}

SYSCALL_DEFINE1(gflux_iopl, unsigned int, level)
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

	ret = gflux_host_iopl(level);
	if (!ret)
		current->thread.iopl_emul = level;
	return ret;
}

SYSCALL_DEFINE3(gflux_ioperm, unsigned long, from, unsigned long, num, int,
		turn_on)
{
	if ((from + num <= from) || (from + num > GFLUX_IOPORT_COUNT))
		return -EINVAL;

	if (turn_on &&
	    (!capable(CAP_SYS_RAWIO) ||
	     security_locked_down(LOCKDOWN_IOPORT)))
		return -EPERM;

	return gflux_host_ioperm(from, num, turn_on);
}

SYSCALL_DEFINE6(mmap, unsigned long, addr, unsigned long, len,
		unsigned long, prot, unsigned long, flags,
		unsigned long, fd, unsigned long, off)
{
	if (offset_in_page(off))
		return -EINVAL;
	return ksys_mmap_pgoff(addr, len, prot, flags, fd, off >> PAGE_SHIFT);
}
