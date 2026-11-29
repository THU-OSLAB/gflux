#ifndef _ASM_GFLUX_SYSCALLS_H
#define _ASM_GFLUX_SYSCALLS_H

#include <asm-generic/syscalls.h>
#include <linux/types.h>
#include <linux/sched.h>

struct pt_regs;
struct perf_event_attr;

asmlinkage long sys_arch_prctl(int option, unsigned long arg2);
asmlinkage long sys_gflux_perf_event_open(
		struct perf_event_attr __user *attr_uptr, pid_t pid, int cpu,
		int group_fd, unsigned long flags);

asmlinkage long sys_gflux_iopl(unsigned int level);
asmlinkage long sys_gflux_ioperm(unsigned long from, unsigned long num,
				int turn_on);

#include <asm/host_syscalls.h>

#endif /* _ASM_GFLUX_SYSCALLS_H */
