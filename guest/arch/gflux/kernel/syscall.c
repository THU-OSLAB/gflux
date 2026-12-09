// SPDX-License-Identifier: GPL-2.0
/*
 * Application system calls, shared by host/linux and host/uos. The host
 * switcher stores the application frame and resumes the guest at
 * gflux_kernel_entry; gflux_user_exit() calls gflux_user_syscall() with the
 * captured registers.
 */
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

/* Only the linux host delegates port I/O; without a definition the system
 * calls resolve to sys_ni_syscall.
 */
cond_syscall(sys_gflux_iopl);
cond_syscall(sys_gflux_ioperm);

#define __SYSCALL(nr, sym) [nr] = sym,
asmlinkage const void *syscall_table[] __read_mostly = {
#include <asm/syscalls_64.h>
};
static_assert(ARRAY_SIZE(syscall_table) == NR_syscalls);
#undef __SYSCALL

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
