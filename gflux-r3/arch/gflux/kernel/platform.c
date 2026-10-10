// SPDX-License-Identifier: GPL-2.0
/* R0 platform syscalls for the user-space Linux runtime. */
#include <linux/console.h>
#include <linux/kernel.h>
#include <linux/math64.h>
#include <linux/time64.h>

#include <asm/platform.h>
#include <asm/boot_profile.h>
#include <asm/seed.h>
#include <asm/irq.h>
#include <asm/ptpool.h>
#include <asm/aspace.h>
#include <asm/exception.h>
#include <asm/return.h>
#include <asm/rewrite.h>
#include <asm/notify.h>
#include <asm/r0_call.h>
#include <asm/irqflags.h>

#include <uapi/gflux/context.h>

#define GFLUX_LANDING_STACK_BYTES (16 * 1024)

unsigned long gflux_memory_start;
unsigned long gflux_physical_bias;
unsigned long gflux_instance_id;
unsigned long gflux_memory_size;
u64 gflux_tsc_hz;
static const struct gflux_shared_segment *image_shared_segments;
static unsigned int image_shared_count;
unsigned long gflux_image_phys(unsigned long offset)
{
	unsigned int i;
	for (i = 0; i < image_shared_count; i++) {
		const struct gflux_shared_segment *s = &image_shared_segments[i];
		if (offset >= s->offset && offset - s->offset < s->bytes)
			return s->physical + offset - s->offset;
	}
	return offset + gflux_physical_bias;
}
EXPORT_SYMBOL(gflux_image_phys);
unsigned long gflux_seed_virt(unsigned long physical)
{
	unsigned int i;

	for (i = 0; i < image_shared_count; i++) {
		const struct gflux_shared_segment *s = &image_shared_segments[i];
		if (physical >= s->physical && physical - s->physical < s->bytes)
			return GFLUX_DIRECT_BASE + s->offset + physical - s->physical;
	}
	return GFLUX_DIRECT_BASE + physical - gflux_physical_bias;
}
EXPORT_SYMBOL(gflux_seed_virt);
int gflux_console_irq = -1;
static u64 platform_tsc_origin;
static u64 platform_rtc_seconds = U64_MAX;
static u64 platform_rtc_tsc;
static unsigned char landing_stack[NR_CPUS][GFLUX_LANDING_STACK_BYTES] __aligned(PAGE_SIZE);

void gflux_console_write(const char *text, unsigned int len)
{
	u64 start = gflux_boot_cycles();
	unsigned int total = len;
	while (len > 0) {
		unsigned int bytes = min(len, 4096U);
		if (gflux_r0_syscall3(GFLUX_R0_SYSCALL_CONSOLE_WRITE,
				      (unsigned long)text, bytes, GFLUX_CONSOLE_WRITE_TEXT) < 0)
			break;
		text += bytes;
		len -= bytes;
	}
	gflux_boot_console(start, total);
}

void __noreturn gflux_cpu_stop(unsigned long code)
{
	gflux_r0_syscall2(GFLUX_R0_SYSCALL_CPU_STOP, code, 0);
	for (;;) cpu_relax();
}

static __noreturn void platform_panic(void)
{
	gflux_cpu_stop(1);
}

static void platform_debug(char *format, ...)
{
	char buffer[512];
	va_list args;
	int size;
	va_start(args, format);
	size = vscnprintf(buffer, sizeof(buffer), format, args);
	va_end(args);
	gflux_console_write(buffer, size);
}


u64 gflux_clock_read(void)
{
	u32 low, high;
	u64 cycles;
	if (!gflux_tsc_hz) {
		platform_debug("[gflux-r3] missing TSC calibration\n");
		platform_panic();
	}
	asm volatile("lfence; rdtsc" : "=a"(low), "=d"(high) : : "memory");
	cycles = (((u64)high << 32) | low) - platform_tsc_origin;
	return mul_u64_u64_div_u64(cycles, NSEC_PER_SEC, gflux_tsc_hz);
}

void gflux_wall_clock_read(struct timespec64 *ts)
{
	u32 low, high;
	u64 elapsed, remainder;

	if (platform_rtc_seconds == U64_MAX) {
		ts->tv_sec = 0;
		ts->tv_nsec = 0;
		return;
	}
	/* Boot RTC resolution is one second. Subsequent reads use the same
	 * invariant guest TSC as the monotonic clock, never CMOS I/O or R0 calls.
	 * The native platform has no suspend/resume implementation; adding one
	 * must rebase this sample if its TSC stops across suspend.
	 */
	asm volatile("lfence; rdtsc" : "=a"(low), "=d"(high) : : "memory");
	elapsed = (((u64)high << 32) | low) - platform_rtc_tsc;
	ts->tv_sec = platform_rtc_seconds + div64_u64_rem(elapsed, gflux_tsc_hz, &remainder);
	ts->tv_nsec = mul_u64_u64_div_u64(remainder, NSEC_PER_SEC, gflux_tsc_hz);
}

#ifdef CONFIG_GFLUX_SELFTEST
#include "../../../../tests/r3/registration.c"
#include "../../../../tests/r3/seed.c"
#endif

void gflux_rebind_notify(void)
{
	unsigned long cpu = raw_smp_processor_id();
	unsigned long stack = (unsigned long)&landing_stack[cpu][GFLUX_LANDING_STACK_BYTES];
	struct gflux_cpu_registration config = {
		.version = GFLUX_CPU_REGISTRATION_VERSION, .size = sizeof(config),
		.notify_handler = (unsigned long)gflux_irq_entry,
		.notify_stack = stack,
		.notify_state = (unsigned long)gflux_current_notify(),
		.mpk = IS_ENABLED(CONFIG_GFLUX_MPK),
	};
	long policy;

	gflux_prepare_exceptions(&config.exception);
	gflux_prepare_return(&config.return_path);
#ifdef CONFIG_GFLUX_SELFTEST
	gflux_test_cpu_registration(&config);
#endif
	policy = gflux_r0_register_cpu((unsigned long)&config);
	if (policy < 0) {
		platform_debug("[gflux-r3] CPU registration failed: %ld\n", policy);
		platform_panic();
	}
	gflux_accept_return_policy(policy);
}

static void platform_console_write(struct console *console, const char *text, unsigned int length)
{
	gflux_console_write(text, length);
}

static struct console platform_console = {
	.name = "gflux-r0", .write = platform_console_write,
	.flags = CON_BOOT | CON_PRINTBUFFER | CON_ENABLED, .index = -1,
};

void __noreturn gflux_start(const struct gflux_boot_info *boot)
{
	u32 low, high;
	gflux_boot_mark("r3.entry");
	if (boot->magic != GFLUX_BOOT_MAGIC || boot->version != GFLUX_BOOT_VERSION ||
	    boot->size != sizeof(*boot) || boot->cpu_id != 0 ||
	    !boot->cpu_count || boot->cpu_count > NR_CPUS) {
		platform_debug("[gflux-r3] invalid boot header: magic=%x version=%u size=%u cpu=%u/%u expected=%zu/%u\n",
			       boot->magic, boot->version, boot->size, boot->cpu_id,
			       boot->cpu_count, sizeof(*boot), NR_CPUS);
		platform_panic();
	}
	gflux_physical_bias = boot->physical_bias;
	if (boot->shared_count > 33 || (boot->shared_count && !boot->shared_segments))
		platform_panic();
	image_shared_segments = (void *)boot->shared_segments;
	image_shared_count = boot->shared_count;
#ifdef CONFIG_GFLUX_SELFTEST
	gflux_test_seed_addresses(boot);
#endif
	gflux_seed_init(boot->seed_state);
	gflux_instance_id = boot->instance_id;
	platform_debug("[gflux-r3] instance=%lu physical_bias=%lx\n", gflux_instance_id, gflux_physical_bias);
	gflux_memory_start = boot->memory_start;
	if (gflux_layout_init(boot)) {
		platform_debug("[gflux-r3] invalid layout: start=%lx size=%lx\n",
			       boot->memory_start, boot->memory_size);
		platform_panic();
	}
	gflux_memory_size = boot->memory_size;
	platform_debug("[gflux-r3] boot header accepted: memory=%lx+%lx pt=%llx+%llx\n",
		       boot->memory_start, boot->memory_size, boot->pt_start, boot->pt_size);
	gflux_pt_boot_info(boot);
	gflux_tsc_hz = boot->tsc_hz;
	platform_rtc_seconds = boot->rtc_seconds;
	platform_rtc_tsc = boot->rtc_tsc;
	asm volatile("rdtsc" : "=a"(low), "=d"(high));
	platform_tsc_origin = ((u64)high << 32) | low;
	register_console(&platform_console);
	platform_debug("[gflux-r3] entry: memory=%lx+%lx tsc_hz=%llu\n",
		    gflux_memory_start, gflux_memory_size, gflux_tsc_hz);
	gflux_start_kernel(boot);
	platform_panic();
}
