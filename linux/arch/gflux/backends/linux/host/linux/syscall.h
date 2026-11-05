/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _FLUX_LINUX_SYSCALL_H
#define _FLUX_LINUX_SYSCALL_H
#include <linux/linkage.h>
asmlinkage long host_syscall(long nr, ...);
#endif
