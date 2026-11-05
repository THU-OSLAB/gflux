// SPDX-License-Identifier: GPL-2.0-only
#include <linux/clocksource.h>
#include <linux/init.h>
#include <linux/math64.h>
#include <linux/sched_clock.h>
#include <linux/time.h>
#include <asm/smp.h>
#include <asm/timer.h>

unsigned long flux_riscv_timebase;

static u64 flux_clock_read(struct clocksource *cs)
{
	return flux_riscv_read_time();
}

static u64 notrace flux_sched_clock_read(void)
{
	return flux_riscv_read_time();
}

static struct clocksource flux_clocksource = {
	.name = "utime",
	.rating = 499,
	.mask = CLOCKSOURCE_MASK(64),
	.flags = CLOCK_SOURCE_IS_CONTINUOUS,
	.read = flux_clock_read,
};

static void delay_ticks(u64 ticks)
{
	u64 start = flux_riscv_read_time();

	while (flux_riscv_read_time() - start < ticks)
		cpu_relax();
}

void __ndelay(unsigned long nsecs)
{
	delay_ticks(DIV_ROUND_UP_ULL((u64)nsecs * flux_riscv_timebase,
				     NSEC_PER_SEC));
}

void __udelay(unsigned long usecs)
{
	delay_ticks(DIV_ROUND_UP_ULL((u64)usecs * flux_riscv_timebase,
				     USEC_PER_SEC));
}

void __const_udelay(unsigned long xloops)
{
	u64 scaled = (u64)xloops * flux_riscv_timebase;

	/* asm-generic passes seconds scaled by 2^32 for both udelay and ndelay. */
	delay_ticks((scaled >> 32) + !!(u32)scaled);
}

void calibrate_delay(void)
{
	/* Delays use the counter frequency supplied at boot. */
}

void __init time_init(void)
{
	int ret;

	/* sched_clock handles conversion and wrap without a lifetime overflow. */
	sched_clock_register(flux_sched_clock_read, 64, flux_riscv_timebase);
	ret = clocksource_register_hz(&flux_clocksource, flux_riscv_timebase);
	if (ret)
		panic("cannot register UTIME clocksource: %d", ret);
	ret = uintr_timer_init();
	if (ret)
		panic("cannot register UTIMER clockevents: %d", ret);
}
