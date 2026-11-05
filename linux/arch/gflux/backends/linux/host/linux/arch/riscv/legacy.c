// SPDX-License-Identifier: GPL-2.0
#include "../../syscall.h"
#include <linux/errno.h>
#include <linux/fcntl.h>
#include <linux/signal.h>
#include <linux/time_types.h>
#include <asm/unistd.h>

long flux_riscv_legacy_syscall(long nr, long a0, long a1, long a2, long a3,
			       long a4, long a5)
{
	struct __kernel_timespec timeout;

	switch (nr) {
	case __NR_open:
		return host_syscall(__NR_openat, AT_FDCWD, a0, a1, a2, 0, 0);
	case __NR_chmod:
		return host_syscall(__NR_fchmodat, AT_FDCWD, a0, a1, 0, 0, 0);
	case __NR_chown:
		return host_syscall(__NR_fchownat, AT_FDCWD, a0, a1, a2, 0, 0);
	case __NR_renameat:
		return host_syscall(__NR_renameat2, a0, a1, a2, a3, 0, 0);
	case __NR_poll:
		timeout.tv_sec = a2 / 1000;
		timeout.tv_nsec = (a2 % 1000) * 1000000;
		return host_syscall(__NR_ppoll, a0, a1,
				    a2 < 0 ? NULL : &timeout, 0,
				    sizeof(sigset_t), 0);
	default:
		return -ENOSYS;
	}
}
