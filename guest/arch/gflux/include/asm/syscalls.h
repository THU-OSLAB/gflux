#ifndef _ASM_GFLUX_SYSCALLS_H
#define _ASM_GFLUX_SYSCALLS_H

#ifdef CONFIG_GFLUX_HOST_LINUX
#include <asm-generic/syscalls.h>
#include <gflux/linux/host_ops.h>
#endif
#include <linux/types.h>
#include <linux/sched.h>

#ifndef CONFIG_GFLUX_HOST_LINUX
#include <asm-generic/syscalls.h>
#endif
struct pt_regs;
struct perf_event_attr;

#ifndef CONFIG_GFLUX_HOST_LINUX
asmlinkage long sys_gflux_mmap(unsigned long addr, unsigned long len,
		unsigned long prot, unsigned long flags, unsigned long fd, unsigned long off);
asmlinkage long sys_gflux_mremap(unsigned long addr, unsigned long old_len,
		unsigned long new_len, unsigned long flags, unsigned long new_addr);
#endif
asmlinkage long sys_arch_prctl(int option, unsigned long arg2);
asmlinkage long sys_gflux_perf_event_open(
		struct perf_event_attr __user *attr_uptr, pid_t pid, int cpu,
		int group_fd, unsigned long flags);


#ifdef CONFIG_GFLUX_HOST_LINUX
asmlinkage long sys_gflux_iopl(unsigned int level);
asmlinkage long sys_gflux_ioperm(unsigned long from, unsigned long num,
				int turn_on);
asmlinkage long sys_gflux_madvise(unsigned long start, size_t len_in, int behavior);
asmlinkage long sys_gflux_mprotect(unsigned long start, size_t len,
				 unsigned long prot);
asmlinkage long sys_gflux_munmap(unsigned long addr, size_t len);
extern const char *gflux_elf_interpreter;
#else
asmlinkage long sys_gflux_iopl(unsigned int level);
asmlinkage long sys_gflux_ioperm(unsigned long from, unsigned long num,
				int turn_on);
asmlinkage long sys_gflux_madvise(unsigned long start, size_t len_in, int behavior);
asmlinkage long sys_gflux_mprotect(unsigned long start, size_t len,
				 unsigned long prot);
asmlinkage long sys_gflux_munmap(unsigned long addr, size_t len);

/* A raw syscall instruction forwarded by the host reuses the application's
 * saved frame after it has already completed irqentry_enter().
 */
void __noreturn gflux_direct_syscall(struct pt_regs *interrupted);
#endif

#endif /* _ASM_GFLUX_SYSCALLS_H */
