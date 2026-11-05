#include <linux/spinlock.h>
#include <linux/time.h>
#include <linux/clocksource.h>
#include <linux/clockchips.h>
#include <linux/cpu.h>
#include <linux/jiffies.h>
#include <linux/module.h>
#include <linux/init.h>
#include <linux/interrupt.h>
#include <linux/irq.h>
#include <linux/tick.h>
#include <asm/host_ops.h>
#include <asm/host_time.h>
#include <asm/ptrace.h>

void read_persistent_clock64(struct timespec64 *ts)
{
	long ret;

	ret = flux_host_read_persistent_clock(ts);
	if (ret < 0) {
		ts->tv_sec = 0;
		ts->tv_nsec = 0;
	}
}

#if !defined(CONFIG_X86_TSC) && !defined(CONFIG_RISCV)

static u64 native_clock(void)
{
	return flux_host_monotonic_ns();
}

static u64 clock_read(struct clocksource *cs)
{
	return native_clock();
}

static struct clocksource flux_clocksource = {
	.name = "flux",
	.rating = 499,
	.mask = CLOCKSOURCE_MASK(64),
	.flags = CLOCK_SOURCE_IS_CONTINUOUS,
	.read = clock_read,
};

static unsigned long long boot_time;

void __ndelay(unsigned long nsecs)
{
	unsigned long long start = native_clock();

	while (native_clock() < start + nsecs)
		;
}

void __udelay(unsigned long usecs)
{
	__ndelay(usecs * NSEC_PER_USEC);
}

void __const_udelay(unsigned long xloops)
{
	__udelay(xloops / 0x10c7ul);
}

void calibrate_delay(void)
{
}

unsigned long long sched_clock(void)
{
	if (!boot_time)
		return 0;

	return native_clock() - boot_time;
}

void __init time_init(void)
{
	int ret;

	boot_time = native_clock();

	ret = clocksource_register_hz(&flux_clocksource, NSEC_PER_SEC);
	if (ret) {
		flux_debug("failed to register clocksource %d\n", ret);
		return;
	}

	uintr_timer_init();

	return;
}
#endif /* !CONFIG_X86_TSC */