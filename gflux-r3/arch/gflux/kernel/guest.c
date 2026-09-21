// SPDX-License-Identifier: GPL-2.0
/* Guest-backed early operations for the existing Linux architecture entry. */
#include <linux/console.h>
#include <linux/anon_inodes.h>
#include <linux/file.h>
#include <linux/fs.h>
#include <linux/init_task.h>
#include <linux/kernel.h>
#include <linux/slab.h>
#include <linux/uio.h>
#include <asm/guest.h>
#include <asm/guest_context.h>
#include <asm/notify.h>
#include <asm/x86/irqflags.h>
#include <uapi/asm/gflux_ops.h>
#include <uapi/asm/host_ops.h>

#define GFLUX_BOOT_HEAP_BYTES (512 * 1024)
#define GFLUX_LANDING_STACK_BYTES (16 * 1024)

unsigned long gflux_guest_memory_start;
static unsigned long guest_memory_size;
u64 gflux_guest_tsc_hz;
static u64 guest_tsc_origin;
static unsigned char boot_heap[GFLUX_BOOT_HEAP_BYTES] __aligned(PAGE_SIZE);
static unsigned long boot_heap_used;
static unsigned char landing_stack[NR_CPUS][GFLUX_LANDING_STACK_BYTES] __aligned(PAGE_SIZE);
static unsigned long guest_fsbases[NR_CPUS];

static long guest_service(unsigned long operation, unsigned long first, unsigned long second)
{
	long result = operation;
	asm volatile("int %3" : "+a"(result) : "D"(first), "S"(second),
		     "i"(GFLUX_SERVICE_VECTOR) : "memory", "cc");
	return result;
}

long gflux_guest_map_pages(unsigned long address, unsigned long physical,
			  unsigned long pages, unsigned long protection)
{
	long result = GFLUX_SERVICE_MAP_KERNEL;
	asm volatile("int %5" : "+a"(result) : "D"(address), "S"(physical),
		     "d"(pages), "c"(protection), "i"(GFLUX_SERVICE_VECTOR) : "memory", "cc");
	return result;
}

long gflux_guest_unmap_pages(unsigned long address, unsigned long pages)
{
	return guest_service(GFLUX_SERVICE_UNMAP_KERNEL, address, pages);
}

static void guest_print(const char *text, int len)
{
	while (len > 0) {
		int bytes = min(len, 4096);
		if (guest_service(GFLUX_SERVICE_PRINT, (unsigned long)text, bytes) < 0)
			break;
		text += bytes;
		len -= bytes;
	}
}

/* Output-only bootstrap console: no inherited host descriptors or poll thread.
 * Stdin is EOF until a serial receive queue is implemented.
 */
static ssize_t guest_stdio_read(struct kiocb *iocb, struct iov_iter *to)
{
	return 0;
}

static ssize_t guest_stdio_write(struct kiocb *iocb, struct iov_iter *from)
{
	char buffer[256];
	ssize_t done = 0;

	while (iov_iter_count(from)) {
		size_t bytes = copy_from_iter(buffer, sizeof(buffer), from);
		long result;

		if (!bytes)
			return done ? done : -EFAULT;
		result = guest_service(GFLUX_SERVICE_PRINT, (unsigned long)buffer, bytes);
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

static const struct file_operations guest_stdio_ops = {
	.read_iter = guest_stdio_read,
	.write_iter = guest_stdio_write,
	.llseek = no_llseek,
};

int gflux_guest_install_stdio(void)
{
	int fd;

	for (fd = 0; fd < 3; fd++) {
		struct file *file = anon_inode_getfile("gflux-r0-stdio",
				&guest_stdio_ops, NULL, fd ? O_WRONLY : O_RDONLY);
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

void __noreturn gflux_guest_stop(unsigned long code)
{
	guest_service(GFLUX_SERVICE_ABORT, code, 0);
	for (;;) cpu_relax();
}

static __noreturn void guest_panic(void)
{
	gflux_guest_stop(1);
}

static void guest_debug(char *format, ...)
{
	char buffer[512];
	va_list args;
	int size;
	va_start(args, format);
	size = vscnprintf(buffer, sizeof(buffer), format, args);
	va_end(args);
	guest_print(buffer, size);
}

static void *guest_mem_alloc(unsigned long size)
{
	unsigned long start;
	if (slab_is_available())
		return kmalloc(size, GFP_KERNEL);
	start = ALIGN(boot_heap_used, 16);
	if (size > sizeof(boot_heap) - start)
		return NULL;
	boot_heap_used = start + size;
	return boot_heap + start;
}

static void guest_mem_free(void *ptr)
{
	/* Early allocations remain reserved for the lifetime of this image. */
	if (ptr && ((unsigned long)ptr < (unsigned long)boot_heap ||
	    (unsigned long)ptr >= (unsigned long)boot_heap + sizeof(boot_heap)))
		kfree(ptr);
}

static void *guest_page_alloc(void *hint, unsigned long size, unsigned long align, int flags)
{
	unsigned long start = (unsigned long)hint;
	if (!is_power_of_2(align) || !IS_ALIGNED(start, align) ||
	    start < gflux_guest_memory_start || size > guest_memory_size ||
	    start - gflux_guest_memory_start > guest_memory_size - size)
		return NULL;
	/* r0 already supplied, zeroed and mapped these exclusively leased pages. */
	return hint;
}

static long guest_gettid(void) { return raw_smp_processor_id() + 1; }
static int guest_getcpu(void) { return raw_smp_processor_id(); }

static unsigned long long guest_time(void)
{
	u32 low, high;
	u64 cycles;
	if (!gflux_guest_tsc_hz) {
		guest_debug("[gflux-r3] missing TSC calibration\n");
		guest_panic();
	}
	asm volatile("lfence; rdtsc" : "=a"(low), "=d"(high) : : "memory");
	cycles = (((u64)high << 32) | low) - guest_tsc_origin;
	return mul_u64_u64_div_u64(cycles, NSEC_PER_SEC, gflux_guest_tsc_hz);
}

void gflux_guest_rebind_notify(void)
{
	unsigned long cpu = raw_smp_processor_id();
	unsigned long stack = (unsigned long)&landing_stack[cpu][GFLUX_LANDING_STACK_BYTES];
	long status;
	asm volatile("int %5" : "=a"(status) : "D"(gflux_uintr_handler), "S"(0UL), "d"(stack),
		     "c"(gflux_current_notify()), "i"(GFLUX_REGISTER_HANDLERS_VECTOR) : "memory", "cc");
	if (status) {
		guest_debug("[gflux-r3] notify registration failed: %ld\n", status);
		guest_panic();
	}
	gflux_guest_register_exceptions();
}

static int guest_register_ipi(int cpu, int vector)
{
	gflux_guest_rebind_notify();
	return 0;
}

static void *guest_timer_alloc(struct gflux_timer_args *args)
{
	if (!args->oneshot || args->cpu != raw_smp_processor_id())
		return NULL;
	return (void *)(unsigned long)(args->cpu + 1);
}

static int guest_timer_set(void *handle, unsigned long delta)
{
	if ((unsigned long)handle != raw_smp_processor_id() + 1)
		return -EINVAL;
	return guest_service(GFLUX_SERVICE_TIMER, delta, 0);
}

static void guest_timer_free(void *handle) { guest_timer_set(handle, 0); }

static int guest_rewrite_exec(void *address, unsigned long length)
{
	extern const char gflux_vdso_start[], gflux_vdso_end[];
	/* The built-in vDSO is part of the validated image, not application input.
	 * General application rewriting remains an explicit unsupported operation.
	 */
	if (length == gflux_vdso_end - gflux_vdso_start &&
	    !memcmp(address, gflux_vdso_start, length))
		return 0;
	guest_debug("[gflux-r3] application rewrite backend unavailable: address=%lx bytes=%lu\n",
		    (unsigned long)address, length);
	return -EOPNOTSUPP;
}

static struct gflux_host_operations guest_ops = {
	.print = guest_print, .panic = guest_panic, .debug = guest_debug,
	.mem_alloc = guest_mem_alloc, .mem_free = guest_mem_free,
	.page_alloc = guest_page_alloc, .time = guest_time,
	.gettid = guest_gettid, .getcpu = guest_getcpu,
	.uintr_register_ipi = guest_register_ipi,
	.timer_alloc = guest_timer_alloc, .timer_set_oneshot = guest_timer_set,
	.timer_free = guest_timer_free, .rewrite_exec = guest_rewrite_exec,
};

static void guest_console_write(struct console *console, const char *text, unsigned int length)
{
	guest_print(text, length);
}

static struct console guest_console = {
	.name = "gflux-r0", .write = guest_console_write,
	.flags = CON_BOOT | CON_PRINTBUFFER | CON_ENABLED, .index = -1,
};

void __noreturn gflux_guest_start(const struct gflux_boot_info *boot)
{
	struct gflux_host_info host = {
		.ops = &guest_ops, .max_cpus = 1, .nr_cpus = 1,
		.fsbases = guest_fsbases,
	};
	u32 low, high;
	char command_line[128];
	if (boot->magic != GFLUX_BOOT_MAGIC || boot->version != GFLUX_BOOT_VERSION ||
	    boot->size != sizeof(*boot) || boot->cpu_id != 0 || boot->cpu_count != 1)
		guest_panic();
	gflux_guest_memory_start = boot->memory_start;
	guest_memory_size = boot->memory_size;
	gflux_guest_tsc_hz = boot->tsc_hz;
	asm volatile("rdtsc" : "=a"(low), "=d"(high));
	guest_tsc_origin = ((u64)high << 32) | low;
	/* printk can invoke sched_clock before start_kernel initializes consoles. */
	extern struct gflux_host_operations *gflux_ops;
	gflux_ops = &guest_ops;
	register_console(&guest_console);
	guest_debug("[gflux-r3] guest entry: memory=%lx+%lx tsc_hz=%llu\n",
		    gflux_guest_memory_start, guest_memory_size, gflux_guest_tsc_hz);
	snprintf(command_line, sizeof(command_line), "mem=%lu keep_bootcon", guest_memory_size);
	gflux_start_kernel(&host, "%s", command_line);
	guest_panic();
}
