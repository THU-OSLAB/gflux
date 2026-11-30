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
