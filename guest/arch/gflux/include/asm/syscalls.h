#ifndef _ASM_GFLUX_SYSCALLS_H
#define _ASM_GFLUX_SYSCALLS_H

#include <linux/types.h>
#include <linux/sched.h>

#include <asm-generic/syscalls.h>

struct pt_regs;
struct perf_event_attr;

asmlinkage long sys_gflux_mmap(unsigned long addr, unsigned long len,
		unsigned long prot, unsigned long flags, unsigned long fd, unsigned long off);
asmlinkage long sys_gflux_get_mempolicy(int __user *policy,
		unsigned long __user *nmask, unsigned long maxnode,
		unsigned long addr, unsigned long flags);
asmlinkage long sys_gflux_mremap(unsigned long addr, unsigned long old_len,
		unsigned long new_len, unsigned long flags, unsigned long new_addr);
asmlinkage long sys_gflux_process_mrelease(int pidfd, unsigned int flags);

asmlinkage long sys_arch_prctl(int option, unsigned long arg2);
asmlinkage long sys_gflux_perf_event_open(
		struct perf_event_attr __user *attr_uptr, pid_t pid, int cpu,
		int group_fd, unsigned long flags);


asmlinkage long sys_gflux_iopl(unsigned int level);
asmlinkage long sys_gflux_ioperm(unsigned long from, unsigned long num,
				int turn_on);
asmlinkage long sys_gflux_madvise(unsigned long start, size_t len_in, int behavior);
asmlinkage long sys_gflux_brk(unsigned long brk);
asmlinkage long sys_gflux_pkey_mprotect(unsigned long start, size_t len,
				       unsigned long prot, int pkey);
asmlinkage long sys_gflux_pkey_alloc(unsigned long flags,
				    unsigned long init_val);
asmlinkage long sys_gflux_pkey_free(int pkey);
asmlinkage long sys_gflux_mprotect(unsigned long start, size_t len,
				 unsigned long prot);
asmlinkage long sys_gflux_munmap(unsigned long addr, size_t len);

#endif /* _ASM_GFLUX_SYSCALLS_H */
