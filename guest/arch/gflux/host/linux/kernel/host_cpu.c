// SPDX-License-Identifier: GPL-2.0
#include "../syscall.h"
#include <linux/prctl.h>
#include <asm/host_cpu.h>
#include <asm/unistd.h>

long gflux_host_set_tsc(unsigned int mode)
{
	return host_syscall(__NR_prctl, PR_SET_TSC, mode, 0, 0, 0, 0);
}

long gflux_host_iopl(unsigned int level)
{
	return host_syscall(__NR_iopl, level);
}

long gflux_host_ioperm(unsigned long from, unsigned long nr, int enable)
{
	return host_syscall(__NR_ioperm, from, nr, enable);
}
