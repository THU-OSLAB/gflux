// SPDX-License-Identifier: GPL-2.0-only
#include <asm/host_task.h>
#include <asm/unistd.h>
#include <asm/host_call.h>

long gflux_host_gettid(void)
{
	return host_gettid();
}
