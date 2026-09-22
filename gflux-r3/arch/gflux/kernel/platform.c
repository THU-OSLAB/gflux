// SPDX-License-Identifier: GPL-2.0
/* R0 platform services for the user-space Linux runtime. */
#include <linux/console.h>
#include <linux/anon_inodes.h>
#include <linux/file.h>
#include <linux/fs.h>
#include <linux/init_task.h>
#include <linux/kernel.h>
#include <linux/slab.h>
#include <linux/uio.h>
#include <asm/platform.h>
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
static u64 platform_tsc_origin;
static unsigned char landing_stack[NR_CPUS][GFLUX_LANDING_STACK_BYTES] __aligned(PAGE_SIZE);

static long platform_service(unsigned long operation, unsigned long first, unsigned long second)
{
	long result = operation;
	asm volatile("int %3" : "+a"(result) : "D"(first), "S"(second),
		     "i"(GFLUX_SERVICE_VECTOR) : "memory", "cc");
	return result;
}

long gflux_r0_map_kernel_pages(unsigned long address, unsigned long physical,
			  unsigned long pages, unsigned long protection)
{
	long result = GFLUX_SERVICE_MAP_KERNEL;
	asm volatile("int %5" : "+a"(result) : "D"(address), "S"(physical),
		     "d"(pages), "c"(protection), "i"(GFLUX_SERVICE_VECTOR) : "memory", "cc");
	return result;
}

long gflux_r0_unmap_kernel_pages(unsigned long address, unsigned long pages)
{
	return platform_service(GFLUX_SERVICE_UNMAP_KERNEL, address, pages);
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

/* Output-only bootstrap console: no inherited host descriptors or poll thread.
 * Stdin is EOF until a serial receive queue is implemented.
 */
static ssize_t platform_stdio_read(struct kiocb *iocb, struct iov_iter *to)
{
	return 0;
}

static ssize_t platform_stdio_write(struct kiocb *iocb, struct iov_iter *from)
{
	char buffer[256];
	ssize_t done = 0;

	while (iov_iter_count(from)) {
		size_t bytes = copy_from_iter(buffer, sizeof(buffer), from);
		long result;

		if (!bytes)
			return done ? done : -EFAULT;
		result = platform_service(GFLUX_SERVICE_PRINT, (unsigned long)buffer, bytes);
		if (result < 0) {
			iov_iter_revert(from, bytes);
			return done ? done : result;
		}
		done += result;
		if (result != bytes) {
			iov_iter_revert(from, bytes - result);
			break;
		}
	}
	return done;
}

static const struct file_operations platform_stdio_ops = {
	.read_iter = platform_stdio_read,
	.write_iter = platform_stdio_write,
	.llseek = no_llseek,
};

int gflux_install_stdio(void)
{
	int fd;

	for (fd = 0; fd < 3; fd++) {
		struct file *file = anon_inode_getfile("gflux-r0-stdio",
				&platform_stdio_ops, NULL, fd ? O_WRONLY : O_RDONLY);
		int error;

		if (IS_ERR(file))
			return PTR_ERR(file);
		error = replace_fd(fd, file, 0);
		fput(file);
		if (error)
			return error;
	}
	return 0;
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
	    boot->size != sizeof(*boot) || boot->cpu_id != 0 || boot->cpu_count != 1)
		platform_panic();
	gflux_memory_start = boot->memory_start;
	if (gflux_layout_init(boot))
		platform_panic();
	gflux_memory_size = boot->memory_size;
	gflux_tsc_hz = boot->tsc_hz;
	asm volatile("rdtsc" : "=a"(low), "=d"(high));
	platform_tsc_origin = ((u64)high << 32) | low;
	register_console(&platform_console);
	platform_debug("[gflux-r3] entry: memory=%lx+%lx tsc_hz=%llu\n",
		    gflux_memory_start, gflux_memory_size, gflux_tsc_hz);
	gflux_start_kernel(boot);
	platform_panic();
}
