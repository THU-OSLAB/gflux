#ifndef _ASM_FLUX_SYSCALLS_H
#define _ASM_FLUX_SYSCALLS_H

#include <asm-generic/syscalls.h>
#include <uapi/asm/host_ops.h>
#include <linux/types.h>
#include <linux/sched.h>

struct pt_regs;
struct perf_event_attr;

asmlinkage long sys_arch_prctl(int option, unsigned long arg2);
asmlinkage long sys_flux_perf_event_open(
		struct perf_event_attr __user *attr_uptr, pid_t pid, int cpu,
		int group_fd, unsigned long flags);



asmlinkage long sys_host_iopl(unsigned int level);
asmlinkage long sys_host_ioperm(unsigned long from, unsigned long num,
				int turn_on);
asmlinkage long sys_flux_madvise(unsigned long start, size_t len_in, int behavior);
asmlinkage long sys_flux_pkey_mprotect(unsigned long start, size_t len,
				       unsigned long prot, int pkey);
asmlinkage long sys_flux_pkey_alloc(unsigned long flags,
				    unsigned long init_val);
asmlinkage long sys_flux_pkey_free(int pkey);
asmlinkage long sys_flux_mprotect(unsigned long start, size_t len,
				 unsigned long prot);
asmlinkage long sys_flux_munmap(unsigned long addr, size_t len);
extern const char *flux_elf_interpreter;

#endif /* _ASM_FLUX_SYSCALLS_H */
