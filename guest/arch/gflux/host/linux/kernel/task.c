// SPDX-License-Identifier: GPL-2.0-only
#include <asm/host_task.h>
#include <asm/unistd.h>
#include "../syscall.h"

long flux_host_gettid(void)
{
	return host_syscall(__NR_gettid);
}
