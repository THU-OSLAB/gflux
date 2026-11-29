// SPDX-License-Identifier: GPL-2.0
#include "../syscall.h"
#include <linux/time.h>
#include <asm/host_time.h>
#include <asm/unistd.h>

int gflux_host_read_persistent_clock(struct timespec64 *time)
{
	return host_syscall(__NR_clock_gettime, CLOCK_REALTIME, time);
}

unsigned long long gflux_host_monotonic_ns(void)
{
	struct timespec64 time;

	if (host_syscall(__NR_clock_gettime, CLOCK_MONOTONIC, &time))
		return 0;
	return (u64)time.tv_sec * NSEC_PER_SEC + time.tv_nsec;
}
