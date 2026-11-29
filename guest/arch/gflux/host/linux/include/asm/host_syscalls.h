/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_GFLUX_HOST_SYSCALLS_H
#define _ASM_GFLUX_HOST_SYSCALLS_H

#include <gflux/linux/host_ops.h>

asmlinkage long sys_mmap(unsigned long addr, unsigned long len,
			 unsigned long prot, unsigned long flags,
			 unsigned long fd, unsigned long off);

#endif /* _ASM_GFLUX_HOST_SYSCALLS_H */
