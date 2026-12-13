// SPDX-License-Identifier: GPL-2.0
#include <linux/errno.h>
#include <linux/init.h>
#include <linux/limits.h>
#include <linux/string.h>
#include <linux/sched.h>
#include <asm/host_ops.h>
#include <asm/host_signal.h>
#include <linux/threads.h>
#include <linux/build_bug.h>
#include <gflux/linux/guest_image.h>
#include <gflux/linux/signal.h>

extern void gflux_host_start_kernel(struct gflux_host_info *host, const char *format, ...)
	__asm__("gflux_start_kernel");

static void (*host_main)(void *);

static void guest_main_task(void *argument)
{
	bool entered;

	/* Manager control targets the userspace init, not its kernel waiter. */
	gflux_control_bind(gflux_ops->control_fd);
	/* The bootstrap is host process code; a successful exec leaves it. */
	entered = gflux_host_code_enter();
	host_main(argument);
	gflux_host_code_leave(entered);
}

const struct gflux_guest_image_description *gflux_guest_image_describe(void)
{
	static const struct gflux_guest_image_description description = {
		.magic = GFLUX_GUEST_IMAGE_MAGIC,
		.version = GFLUX_GUEST_IMAGE_VERSION,
		.bytes = sizeof(struct gflux_guest_image_description),
		.arch = GFLUX_GUEST_IMAGE_X86,
		.features = GFLUX_GUEST_IMAGE_POSIX_USER_RETURN |
			(IS_ENABLED(CONFIG_SMP) ? GFLUX_GUEST_IMAGE_SMP : 0) |
			(IS_ENABLED(CONFIG_RING2) ? GFLUX_GUEST_IMAGE_RING2 : 0) |
			(IS_ENABLED(CONFIG_GFLUX_DETACH) ? GFLUX_GUEST_IMAGE_DETACH : 0),
		.max_cpus = NR_CPUS,
		.host_bytes = sizeof(struct gflux_guest_image_host),
		.ops_bytes = sizeof(struct gflux_host_operations),
		.irq_bytes = sizeof(int),
		.physical_base = GFLUX_PHYS_BASE,
		.signal_slots = GFLUX_SIGNAL_STACK_SLOTS,
	};

	BUILD_BUG_ON(sizeof(struct gflux_guest_image_description) != 48);
	BUILD_BUG_ON(sizeof(struct gflux_guest_image_host) != 72);
	return &description;
}

int __init gflux_guest_image_start(const struct gflux_guest_image_host *host, const char *command_line)
{
	static struct gflux_host_info binding;
	static char interpreter[PATH_MAX] __ro_after_init;

	if (!host || !command_line || !host->operations || !host->main ||
	    host->cpus < 1 || host->cpus > NR_CPUS || !host->wait_status)
		return -EINVAL;

	/* Later execs can run on guest_cr3, without the host runtime heap. */
	if (host->interpreter && strscpy(interpreter, host->interpreter) < 0)
		return -ENAMETOOLONG;
	binding.elf_interpreter = interpreter;
	binding.hwcap = host->hwcap;
	binding.hwcap2 = host->hwcap2;
	binding.ops = (struct gflux_host_operations *)host->operations;
	host_main = host->main;
	binding.main = guest_main_task;
	binding.max_cpus = host->possible_cpus;
	binding.nr_cpus = host->cpus;
	binding.wait_status = host->wait_status;
	binding.counter_hz = host->counter_hz;
	gflux_host_start_kernel(&binding, "%s", command_line);
	return -EIO;
}
