// SPDX-License-Identifier: GPL-2.0
#include <linux/time.h>
#include <linux/timekeeping.h>
#include <asm/host_call.h>

void read_persistent_clock64(struct timespec64 *ts)
{
	long ret;

	ret = host_clock_gettime(CLOCK_REALTIME, ts);
	if (ret < 0) {
		ts->tv_sec = 0;
		ts->tv_nsec = 0;
	}
}
