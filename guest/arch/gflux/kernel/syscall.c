// SPDX-License-Identifier: GPL-2.0
/* Application SYSCALL and host process calls use different argument registers. */
#define pr_fmt(fmt) "sys: " fmt

#include <linux/entry-common.h>
#include <linux/err.h>
#include <linux/linkage.h>
#include <linux/mm.h>
#include <linux/nospec.h>
#include <linux/perf_event.h>
#include <linux/sched.h>
#include <linux/sched/task_stack.h>
#include <linux/string.h>
#include <linux/syscalls.h>

#include <asm/current.h>
#include <asm/fpu.h>
#include <asm/processor.h>
#include <asm/switcher.h>
#include <asm/syscall.h>
#include <asm/syscalls.h>

typedef long (*syscall_ptr_t)(long a1, ...);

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

static __always_inline syscall_ptr_t lookup_syscall(unsigned int nr)
{
	if (unlikely(nr >= NR_syscalls))
		return NULL;
	return (syscall_ptr_t)syscall_table[array_index_nospec(nr, NR_syscalls)];
}

/* A system call from the application; regs hold its registers. */
void gflux_user_syscall(struct pt_regs *regs)
{
	syscall_ptr_t sys_fn;
	int nr = regs->orig_ax;

	nr = syscall_enter_from_user_mode(regs, nr);
	instrumentation_begin();
	sys_fn = lookup_syscall(nr);
	if (sys_fn)
		regs->ax = sys_fn(regs->di, regs->si, regs->dx,
				  regs->r10, regs->r8, regs->r9);
	else if (nr != -1)
		regs->ax = sys_ni_syscall();
	instrumentation_end();
	syscall_exit_to_user_mode(regs);
}

/* Called by gflux_syscall_env on the host thread stack. */
asmlinkage void syscall_entry_env(struct pt_regs *regs, int nr)
{
	struct pt_regs *old_regs = current->thread.regs;
	syscall_ptr_t sys_fn;

	/* The host called gflux_syscall_env(); its return address is on the stack. */
	current->thread.regs = regs;
	regs->umode = 1;
	regs->orig_ax = regs->ax = nr;
	regs->ip = *(u64 *)regs->sp;
	regs->sp += sizeof(u64);
	enter_from_user_mode(regs);
	nr = syscall_enter_from_user_mode_work(regs, nr);
	instrumentation_begin();

	current->thread.host_uaccess = true;
	sys_fn = lookup_syscall(nr);
	if (sys_fn)
		regs->ax = sys_fn(regs->si, regs->dx, regs->cx,
				  regs->r8, regs->r9, *(u64 *)regs->sp);
	else if (nr != -1)
		regs->ax = sys_ni_syscall();
	current->thread.host_uaccess = false;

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

SYSCALL_DEFINE6(mmap, unsigned long, addr, unsigned long, len,
		unsigned long, prot, unsigned long, flags,
		unsigned long, fd, unsigned long, off)
{
	if (offset_in_page(off))
		return -EINVAL;
	return ksys_mmap_pgoff(addr, len, prot, flags, fd, off >> PAGE_SHIFT);
}
