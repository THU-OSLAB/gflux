// SPDX-License-Identifier: GPL-2.0
#include <linux/errno.h>
#include <linux/init.h>
#include <linux/sched.h>
#include <asm/signal.h>
#include <linux/threads.h>
#include <linux/build_bug.h>
#include <gflux/linux/guest_image.h>
#include <asm/host_ops.h>
#include <gflux/linux/signal.h>

extern void gflux_host_start_kernel(struct gflux_host_info *host, const char *format, ...)
	__asm__("gflux_start_kernel");

static void (*host_main)(void *);

static void guest_main_task(void *argument)
{
	/* Manager control targets the userspace init, not its kernel waiter. */
	gflux_signal_register_init_task(current);
	host_main(argument);
}

const struct gflux_guest_image_description *gflux_guest_image_describe(void)
{
	static const struct gflux_guest_image_description description = {
		.magic = GFLUX_GUEST_IMAGE_MAGIC,
		.version = GFLUX_GUEST_IMAGE_VERSION,
		.bytes = sizeof(struct gflux_guest_image_description),
		.arch = GFLUX_GUEST_IMAGE_X86,
		.return_address = GFLUX_RETURN_ADDR,
		.return_bytes = GFLUX_RETURN_AREA_SIZE,
		.features = GFLUX_GUEST_IMAGE_POSIX_USER_RETURN |
			(IS_ENABLED(CONFIG_SMP) ? GFLUX_GUEST_IMAGE_SMP : 0),
		.max_cpus = NR_CPUS,
		.host_bytes = sizeof(struct gflux_guest_image_host),
		.ops_bytes = sizeof(struct gflux_host_operations),
		.irq_bytes = sizeof(int),
		.physical_base = GFLUX_PHYS_BASE,
		.rodata_address = GFLUX_RODATA_ADDR,
		.signal_slots = GFLUX_SIGNAL_STACK_SLOTS,
	};

	BUILD_BUG_ON(sizeof(struct gflux_guest_image_description) != 72);
	BUILD_BUG_ON(GFLUX_SYSCALL_FLAGS_STACK_ADDR - GFLUX_RETURN_ADDR != 8192);
	BUILD_BUG_ON(GFLUX_SYSCALL_FLAGS_STACK_SIZE != 8192);
	BUILD_BUG_ON(sizeof(struct gflux_guest_image_host) != 80);
	return &description;
}

int __init gflux_guest_image_start(const struct gflux_guest_image_host *host, const char *command_line)
{
	static struct gflux_host_info binding;

	if (!host || !command_line || !host->operations || !host->main ||
	    !host->irq_endpoints ||
	    host->cpus < 1 || host->cpus > NR_CPUS || !host->fsbases || !host->wait_status)
		return -EINVAL;

	binding.elf_interpreter = host->interpreter;
	binding.hwcap = host->hwcap;
	binding.hwcap2 = host->hwcap2;
	binding.ops = (struct gflux_host_operations *)host->operations;
	binding.irq_endpoints = host->irq_endpoints;
	host_main = host->main;
	binding.main = guest_main_task;
	binding.fsbases = host->fsbases;
	binding.max_cpus = host->possible_cpus;
	binding.nr_cpus = host->cpus;
	binding.wait_status = host->wait_status;
	binding.counter_hz = host->counter_hz;
	gflux_host_start_kernel(&binding, "%s", command_line);
	return -EIO;
}
