/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_GFLUX_HOST_SYSCALLS_H
#define _ASM_GFLUX_HOST_SYSCALLS_H

asmlinkage long sys_gflux_mmap(unsigned long addr, unsigned long len,
		unsigned long prot, unsigned long flags, unsigned long fd, unsigned long off);
asmlinkage long sys_gflux_mremap(unsigned long addr, unsigned long old_len,
		unsigned long new_len, unsigned long flags, unsigned long new_addr);

asmlinkage long sys_gflux_madvise(unsigned long start, size_t len_in, int behavior);
asmlinkage long sys_gflux_mprotect(unsigned long start, size_t len,
				 unsigned long prot);
asmlinkage long sys_gflux_munmap(unsigned long addr, size_t len);

/* A raw syscall instruction forwarded by the host reuses the application's
 * saved frame after it has already completed irqentry_enter().
 */
void __noreturn gflux_direct_syscall(struct pt_regs *interrupted);

#endif /* _ASM_GFLUX_HOST_SYSCALLS_H */
