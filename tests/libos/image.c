// SPDX-License-Identifier: GPL-2.0
/* This page is read before its first store; it must not be shared writable. */
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/mm.h>
#include <linux/completion.h>
#include <linux/smp.h>
#include <asm/page.h>
#include <asm/platform.h>
#include <asm/r0_call.h>

static struct {
	unsigned long value;
	u8 padding[PAGE_SIZE - sizeof(unsigned long)];
} probe __aligned(PAGE_SIZE) = { .value = 0x13579bdf };

static struct {
	unsigned long lane[2];
	u8 padding[PAGE_SIZE - 2 * sizeof(unsigned long)];
} concurrent __aligned(PAGE_SIZE) = { .lane = { 0x2468, 0x2468 } };

static void image_remote_write(void *done)
{
	WRITE_ONCE(concurrent.lane[1], gflux_instance_id);
	complete(done);
}

static int __init gflux_image_test(void)
{
	long before, after;
	unsigned long physical;

	BUG_ON(READ_ONCE(probe.value) != 0x13579bdf);
	before = gflux_abi_syscall1(GFLUX_R0_SYSCALL_IMAGE_PRIVATE, 0);
	BUG_ON(before < 0);
	WRITE_ONCE(probe.value, gflux_instance_id);
	after = gflux_abi_syscall1(GFLUX_R0_SYSCALL_IMAGE_PRIVATE, 0);
	BUG_ON(after != before + 1 || READ_ONCE(probe.value) != gflux_instance_id);
	physical = __pa(&probe);
	BUG_ON(physical != (unsigned long)&probe - GFLUX_DIRECT_BASE + gflux_physical_bias);
	BUG_ON(__va(physical) != &probe);
	BUG_ON(gflux_abi_syscall1(GFLUX_R0_SYSCALL_IMAGE_PRIVATE, 0) != after);
	if (num_online_cpus() > 1) {
		DECLARE_COMPLETION_ONSTACK(done);
		int remote = cpumask_any_but(cpu_online_mask, smp_processor_id());

		BUG_ON(smp_call_function_single(remote, image_remote_write, &done, false));
		WRITE_ONCE(concurrent.lane[0], gflux_instance_id);
		wait_for_completion(&done);
		BUG_ON(READ_ONCE(concurrent.lane[0]) != gflux_instance_id ||
		       READ_ONCE(concurrent.lane[1]) != gflux_instance_id);
	}
	pr_info("gflux image backing test passed: first_write=1 read_shared=1 instance_value=%lu physical_stable=1 copied_pages=%ld\n",
		gflux_instance_id, after);
	return 0;
}
late_initcall(gflux_image_test);
