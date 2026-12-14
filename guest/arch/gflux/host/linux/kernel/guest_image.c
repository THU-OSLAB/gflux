// SPDX-License-Identifier: GPL-2.0
#include <linux/build_bug.h>
#include <linux/init.h>
#include <linux/threads.h>
#include <gflux/linux/layout.h>
#include <gflux/linux/guest_image.h>
#include <gflux/linux/signal.h>

const struct gflux_guest_exports *__init gflux_guest_exports(void)
{
	static const struct gflux_guest_exports exports __initconst = {
		.description = {
			.magic = GFLUX_GUEST_IMAGE_MAGIC,
			.version = GFLUX_GUEST_IMAGE_VERSION,
			.bytes = sizeof(struct gflux_guest_image_description),
			.arch = GFLUX_GUEST_IMAGE_X86,
			.features = GFLUX_GUEST_IMAGE_POSIX_USER_RETURN |
				(IS_ENABLED(CONFIG_SMP) ? GFLUX_GUEST_IMAGE_SMP : 0),
			.max_cpus = NR_CPUS,
			.host_bytes = sizeof(struct gflux_host_info),
			.physical_base = GFLUX_PHYS_BASE,
			.signal_slots = GFLUX_SIGNAL_STACK_SLOTS,
		},
		.start = gflux_guest_image_start,
		.syscall = gflux_syscall_env,
		.exec = gflux_kernel_exec,
		.signal = gflux_signal_handler,
	};

	BUILD_BUG_ON(sizeof(struct gflux_guest_image_description) != 40);
	BUILD_BUG_ON(sizeof(struct gflux_host_info) != 64);
	BUILD_BUG_ON(sizeof(struct gflux_guest_exports) != 72);
	return &exports;
}
