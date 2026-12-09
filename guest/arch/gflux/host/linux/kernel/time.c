// SPDX-License-Identifier: GPL-2.0
#include <linux/errno.h>
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/kstrtox.h>
#include <linux/time.h>

#include <asm/host_call.h>
#include <asm/time.h>

/*
 * TSC can be unstable due to cpufreq or due to unsynced TSCs. Virtual
 * machines may omit CPUID leaves 0x15 and 0x16, so the manager passes the
 * frequency on the command line when it knows it.
 */
static unsigned int __initdata tsc_early_khz;

static int __init setup_tsc_early_khz(char *arg)
{
	unsigned int khz;

	if (!arg || kstrtouint(arg, 0, &khz) || !khz)
		return -EINVAL;
	tsc_early_khz = khz;
	return 0;
}
early_param("tsc_early_khz", setup_tsc_early_khz);

u32 __init gflux_host_tsc_khz(bool *override)
{
	*override = tsc_early_khz != 0;
	return tsc_early_khz;
}

void gflux_host_wall_clock_read(struct timespec64 *ts)
{
	if (host_clock_gettime(CLOCK_REALTIME, ts) < 0) {
		ts->tv_sec = 0;
		ts->tv_nsec = 0;
	}
}
