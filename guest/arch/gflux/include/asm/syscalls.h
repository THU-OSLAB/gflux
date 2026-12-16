#ifndef _ASM_GFLUX_SYSCALLS_H
#define _ASM_GFLUX_SYSCALLS_H

#include <asm-generic/syscalls.h>
#include <linux/types.h>
#include <linux/sched.h>

struct pt_regs;
struct perf_event_attr;

asmlinkage void syscall_entry_env(struct pt_regs *regs, int nr);
asmlinkage long sys_arch_prctl(int option, unsigned long arg2);
asmlinkage long sys_gflux_perf_event_open(
		struct perf_event_attr __user *attr_uptr, pid_t pid, int cpu,
		int group_fd, unsigned long flags);

#endif /* _ASM_GFLUX_SYSCALLS_H */
