// SPDX-License-Identifier: GPL-2.0
#include <linux/errno.h>
#include <linux/init.h>
#include <linux/sched.h>
#include <asm/signal.h>
#include <linux/threads.h>
#include <linux/build_bug.h>
#include <gflux/native.h>
#include <asm/host_ops.h>
#include <asm/mpk.h>
#include <uapi/asm/flux_ops.h>
#include <flux/signal_abi_common.h>

extern void gflux_host_start_kernel(struct flux_host_info *host, const char *format, ...)
	__asm__("flux_start_kernel");

static void (*native_main)(void *);

static void native_main_task(void *argument)
{
	/* Manager control targets the userspace init, not its kernel waiter. */
	flux_signal_register_init_task(current);
	native_main(argument);
}

const struct gflux_native_description *gflux_native_describe(void)
{
	static const struct gflux_native_description description = {
		.magic = GFLUX_NATIVE_MAGIC,
		.version = GFLUX_NATIVE_VERSION,
		.bytes = sizeof(struct gflux_native_description),
#ifdef CONFIG_RISCV
		.arch = GFLUX_NATIVE_RISCV,
		.kernel_key = 1,
		.application_key = 2,
		.shared_key = 3,
#else
		.arch = GFLUX_NATIVE_X86,
		.return_address = FLUX_MPK_RETURN_ADDR,
		.return_bytes = FLUX_MPK_RETURN_AREA_SIZE,
		.kernel_key = 0,
		.application_key = 1,
		.shared_key = 2,
#endif
		.features = (IS_ENABLED(CONFIG_GFLUX_UINTR) ? GFLUX_NATIVE_UINTR : 0) |
			(IS_ENABLED(CONFIG_GFLUX_MPK) || IS_ENABLED(CONFIG_GFLUX_RISCV_MPK) ? GFLUX_NATIVE_MPK : 0) |
			(IS_ENABLED(CONFIG_GFLUX_UPF_MM) ? GFLUX_NATIVE_UMM : 0) |
			(IS_ENABLED(CONFIG_SMP) ? GFLUX_NATIVE_SMP : 0) |
			(IS_ENABLED(CONFIG_GFLUX_FNET) ? GFLUX_NATIVE_FNET : 0) |
			(IS_ENABLED(CONFIG_GFLUX_SPDK) ? GFLUX_NATIVE_SPDK : 0) |
			(IS_ENABLED(CONFIG_GFLUX_DIRECT_LIBC) ? GFLUX_NATIVE_DIRECT_LIBC : 0) |
			(IS_ENABLED(CONFIG_GFLUX_RUNC) ? GFLUX_NATIVE_EXEC_CONTROL : 0),
		.max_cpus = NR_CPUS,
		.host_bytes = sizeof(struct gflux_native_host),
		.ops_bytes = sizeof(struct flux_host_operations),
		.uipi_bytes = sizeof(struct flux_uipi_pcpu),
		.physical_base = FLUX_PHYS_BASE,
		.rodata_address = FLUX_RODATA_ADDR,
		.application_rights = (IS_ENABLED(CONFIG_GFLUX_MPK) || IS_ENABLED(CONFIG_GFLUX_RISCV_MPK)) ? FLUX_MPK_APP_PKRU : 0,
		.signal_slots = FLUX_SIGNAL_STACK_SLOTS,
	};

	BUILD_BUG_ON(sizeof(struct gflux_native_description) != 88);
#ifndef CONFIG_RISCV
	BUILD_BUG_ON(FLUX_SYSCALL_FLAGS_STACK_ADDR - FLUX_MPK_RETURN_ADDR != 8192);
	BUILD_BUG_ON(FLUX_SYSCALL_FLAGS_STACK_SIZE != 8192);
#endif
	BUILD_BUG_ON(sizeof(struct gflux_native_host) != 88);
	return &description;
}

int __init gflux_native_start(const struct gflux_native_host *host, const char *command_line)
{
	static struct flux_host_info binding;

	if (!host || !command_line || !host->operations || !host->main ||
	    host->cpus < 1 || host->cpus > NR_CPUS || !host->fsbases || !host->wait_status)
		return -EINVAL;

	binding.elf_interpreter = host->interpreter;
	binding.hwcap = host->hwcap;
	binding.hwcap2 = host->hwcap2;
	binding.ops = (struct flux_host_operations *)host->operations;
#ifdef CONFIG_GFLUX_SPDK
	binding.spdk = host->spdk;
#endif
	binding.uipi = host->uipi;
	native_main = host->main;
	binding.main = native_main_task;
	binding.fsbases = host->fsbases;
	binding.max_cpus = host->possible_cpus;
	binding.nr_cpus = host->cpus;
	binding.wait_status = host->wait_status;
	binding.counter_hz = host->counter_hz;
	gflux_host_start_kernel(&binding, "%s", command_line);
	return -EIO;
}
