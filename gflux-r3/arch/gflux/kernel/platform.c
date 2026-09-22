// SPDX-License-Identifier: GPL-2.0
/* R0 platform services for the user-space Linux runtime. */
#include <linux/console.h>
#include <linux/file.h>
#include <linux/fs.h>
#include <linux/init_syscalls.h>
#include <linux/init_task.h>
#include <linux/kernel.h>
#include <linux/kdev_t.h>
#include <linux/sched/signal.h>
#include <linux/slab.h>
#include <linux/syscalls.h>
#include <asm/platform.h>
#include <asm/ptpool.h>
#include <asm/aspace.h>
#include <asm/context.h>
#include <asm/rewrite.h>
#include <asm/notify.h>
#include <asm/x86/irqflags.h>
#include <uapi/asm/gflux_ops.h>

#define GFLUX_LANDING_STACK_BYTES (16 * 1024)

unsigned long gflux_memory_start;
unsigned long gflux_memory_size;
u64 gflux_tsc_hz;
int gflux_console_irq = -1;
static u64 platform_tsc_origin;
static unsigned char landing_stack[NR_CPUS][GFLUX_LANDING_STACK_BYTES] __aligned(PAGE_SIZE);

static long platform_service(unsigned long operation, unsigned long first, unsigned long second)
{
	long result = operation;
	asm volatile("int %3" : "+a"(result) : "D"(first), "S"(second),
		     "i"(GFLUX_SERVICE_VECTOR) : "memory", "cc");
	return result;
}

void gflux_console_write(const char *text, unsigned int len)
{
	while (len > 0) {
		unsigned int bytes = min(len, 4096U);
		if (platform_service(GFLUX_SERVICE_PRINT, (unsigned long)text, bytes) < 0)
			break;
		text += bytes;
		len -= bytes;
	}
}

int __init gflux_install_stdio(void)
{
	struct file *file;
	int fd, ret;
	dev_t device = MKDEV(229, 0); /* Linux hvc0 */

	if (gflux_console_irq < 0)
		return -ENODEV;
	ret = init_mkdir("/dev", 0755);
	if (ret && ret != -EEXIST)
		return ret;
	ret = init_mknod("/dev/hvc0", S_IFCHR | 0600, new_encode_dev(device));
	if (ret && ret != -EEXIST)
		return ret;
	if (!current->signal->leader) {
		ret = ksys_setsid();
		if (ret < 0)
			return ret;
	}
	file = filp_open("/dev/hvc0", O_RDWR, 0);
	if (IS_ERR(file))
		return PTR_ERR(file);
	if (!S_ISCHR(file_inode(file)->i_mode) || file_inode(file)->i_rdev != device) {
		fput(file);
		return -EINVAL;
	}
	for (fd = 0; fd < 3; fd++) {
		ret = replace_fd(fd, file, 0);
		if (ret < 0)
			break;
	}
	fput(file);
	return ret < 0 ? ret : 0;
}

void __noreturn gflux_stop(unsigned long code)
{
	platform_service(GFLUX_SERVICE_ABORT, code, 0);
	for (;;) cpu_relax();
}

static __noreturn void platform_panic(void)
{
	gflux_stop(1);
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

void gflux_rebind_notify(void)
{
	unsigned long cpu = raw_smp_processor_id();
	unsigned long stack = (unsigned long)&landing_stack[cpu][GFLUX_LANDING_STACK_BYTES];
	long status;
	asm volatile("int %5" : "=a"(status) : "D"(gflux_uintr_handler), "S"(0UL), "d"(stack),
		     "c"(gflux_current_notify()), "i"(GFLUX_REGISTER_HANDLERS_VECTOR) : "memory", "cc");
	if (status) {
		platform_debug("[gflux-r3] notify registration failed: %ld\n", status);
		platform_panic();
	}
	gflux_register_exceptions();
}

long gflux_timer_set(unsigned long delta)
{
	return platform_service(GFLUX_SERVICE_TIMER, delta, 0);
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
	if (boot->magic != GFLUX_BOOT_MAGIC || boot->version != GFLUX_BOOT_VERSION ||
	    boot->size != sizeof(*boot) || boot->cpu_id != 0 ||
	    !boot->cpu_count || boot->cpu_count > NR_CPUS)
		platform_panic();
	gflux_memory_start = boot->memory_start;
	if (gflux_layout_init(boot))
		platform_panic();
	gflux_memory_size = boot->memory_size;
	gflux_pt_boot_info(boot);
	gflux_tsc_hz = boot->tsc_hz;
	asm volatile("rdtsc" : "=a"(low), "=d"(high));
	platform_tsc_origin = ((u64)high << 32) | low;
	register_console(&platform_console);
	platform_debug("[gflux-r3] entry: memory=%lx+%lx tsc_hz=%llu\n",
		    gflux_memory_start, gflux_memory_size, gflux_tsc_hz);
	gflux_start_kernel(boot);
	platform_panic();
}
