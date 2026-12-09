// SPDX-License-Identifier: GPL-2.0
/* gflux device transport only. Unmodified Linux hvc/N_TTY own TTY semantics. */
#include <linux/console.h>
#include <linux/init.h>
#include <asm/platform.h>
#include <asm/host_call.h>
#include <gflux/uos/syscall.h>
#include <gflux/uos/boot.h>
#include "hvc_console.h"

static ssize_t gflux_hvc_get(u32 term, u8 *buffer, size_t count)
{
	return gflux_abi_syscall2(GFLUX_HOST_SYSCALL_CONSOLE_READ, (unsigned long)buffer,
		min_t(size_t, count, 256));
}

static ssize_t gflux_hvc_put(u32 term, const u8 *buffer, size_t count)
{
	int ret = gflux_abi_syscall3(GFLUX_HOST_SYSCALL_CONSOLE_WRITE, (unsigned long)buffer,
		min_t(size_t, count, 256), GFLUX_CONSOLE_WRITE_RAW);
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
	/* Generic hvc's guest-local polling task owns input readiness. */

	hp = hvc_alloc(0, 0, &gflux_hvc_ops, 256);
	if (IS_ERR(hp))
		return PTR_ERR(hp);
	hvc_resize(hp, ws);
	pr_info("gflux guest TTY ready: hvc0 local polling\n");
	return 0;
}
device_initcall(gflux_hvc_init);
