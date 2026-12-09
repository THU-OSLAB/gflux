/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_GFLUX_UNISTD_H
#define _ASM_GFLUX_UNISTD_H

#ifdef CONFIG_GFLUX_HOST_LINUX
#include <asm/host_unistd.h>
#endif

#ifdef CONFIG_X86_64

#include <asm/unistd_64.h>

#define NR_syscalls (__NR_syscalls)

#define __ARCH_WANT_SYS_TIME
#define __ARCH_WANT_SYS_UTIME
#define __ARCH_WANT_SYS_FORK
#define __ARCH_WANT_SYS_VFORK
#define __ARCH_WANT_SYS_CLONE
#define __ARCH_WANT_SYS_CLONE3
#define __ARCH_WANT_SYS_WAITPID
#define __ARCH_WANT_NEW_STAT
#define __ARCH_WANT_SET_GET_RLIMIT
#define __ARCH_WANT_TIME32_SYSCALLS
#define __ARCH_WANT_SYS_ALARM
#define __ARCH_WANT_SYS_PAUSE
#define __ARCH_WANT_SYS_SIGNAL
#define __ARCH_WANT_SYS_SIGPENDING
#define __ARCH_WANT_SYS_SIGPROCMASK
#define __ARCH_WANT_SYS_GETPGRP

#else
#error "gflux only supports x86_64"
#endif

#endif
