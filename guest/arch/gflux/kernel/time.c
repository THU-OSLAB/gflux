// SPDX-License-Identifier: GPL-2.0-only
#include <linux/time.h>
#include <linux/timekeeping.h>

#include <asm/host_call.h>

void read_persistent_clock64(struct timespec64 *ts)
{
	if (host_clock_gettime(CLOCK_REALTIME, ts) < 0) {
		ts->tv_sec = 0;
		ts->tv_nsec = 0;
	}
}
