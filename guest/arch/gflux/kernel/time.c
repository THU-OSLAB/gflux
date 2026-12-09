// SPDX-License-Identifier: GPL-2.0-only
/* Persistent clock shared by both host implementations. */
#include <linux/time.h>
#include <linux/timekeeping.h>

#include <asm/time.h>

void read_persistent_clock64(struct timespec64 *ts)
{
	gflux_host_wall_clock_read(ts);
}
