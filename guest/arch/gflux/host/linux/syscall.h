/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _GFLUX_LINUX_SYSCALL_H
#define _GFLUX_LINUX_SYSCALL_H
#include <linux/linkage.h>
asmlinkage long host_syscall(long nr, ...);
#endif
