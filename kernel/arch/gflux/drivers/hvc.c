// SPDX-License-Identifier: GPL-2.0
/* gFlux device transport only. Unmodified Linux hvc/N_TTY own TTY semantics. */
#include <linux/console.h>
#include <linux/init.h>
#include <asm/platform.h>
#include <asm/boot_profile.h>
#include <asm/r0_call.h>
#include <uapi/gflux/syscall.h>
#include <uapi/gflux/boot.h>
#include "hvc_console.h"
#include <asm/gflux-hvc-api.h>

static GFLUX_HVC_RESULT gflux_hvc_get(GFLUX_HVC_READ_ARGS)
{
	return gflux_abi_syscall2(GFLUX_R0_SYSCALL_CONSOLE_READ, (unsigned long)buffer,
		min_t(size_t, count, 256));
}

static GFLUX_HVC_RESULT gflux_hvc_put(GFLUX_HVC_WRITE_ARGS)
{
	u64 start = gflux_boot_cycles();
	int ret = gflux_abi_syscall3(GFLUX_R0_SYSCALL_CONSOLE_WRITE, (unsigned long)buffer,
		min_t(size_t, count, 256), GFLUX_CONSOLE_WRITE_RAW);
	gflux_boot_console(start, ret > 0 ? ret : 0);
	return ret;
}

static const struct hv_ops gflux_hvc_ops = {
	.get_chars = gflux_hvc_get,
	.put_chars = gflux_hvc_put,
};

/* Follow the HVC early-console discovery contract. The console device is
 * registered here; hvc_alloc later attaches its TTY driver before /init.
 * Generic console_on_rootfs can then open the ordinary /dev/console node.
 */
static int __init gflux_hvc_console_init(void)
{
	int ret = add_preferred_console("hvc", 0, NULL);

	if (ret)
		return ret;
	return hvc_instantiate(0, 0, &gflux_hvc_ops);
}
console_initcall(gflux_hvc_console_init);

static int __init gflux_hvc_init(void)
{
	struct hvc_struct *hp;
	struct winsize ws = { .ws_row = 24, .ws_col = 80 };
	/* Generic hvc's R3-local polling worker owns input readiness. */

	hp = hvc_alloc(0, 0, &gflux_hvc_ops, 256);
	if (IS_ERR(hp))
		return PTR_ERR(hp);
	hvc_resize(hp, ws);
	pr_info("gflux native TTY ready: hvc0 local polling\n");
	return 0;
}
device_initcall(gflux_hvc_init);
