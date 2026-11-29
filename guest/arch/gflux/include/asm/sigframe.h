/* SPDX-License-Identifier: GPL-2.0 */
/* Adapted from Linux v6.6 x86. Frame layout is part of the guest signal ABI. */
#ifndef _ASM_X86_SIGFRAME_H
#define _ASM_X86_SIGFRAME_H

#ifdef CONFIG_GFLUX_HOST_LINUX
#include <uapi/asm/sigcontext.h>
#include <asm/siginfo.h>
#include <asm/ucontext.h>
#endif
#include <linux/compat.h>

#ifndef CONFIG_GFLUX_HOST_LINUX
#include <asm/siginfo.h>
#include <asm/ucontext.h>

#include <uapi/asm/sigcontext.h>
#endif
struct rt_sigframe {
	char __user *pretcode;
	struct ucontext uc;
	struct siginfo info;
	/* fp state follows here */
};

#endif /* _ASM_X86_SIGFRAME_H */
