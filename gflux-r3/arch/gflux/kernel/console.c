// SPDX-License-Identifier: GPL-2.0
/* R3 printk and boot stdio use R0 serial output, never inherited host FDs. */
#include <linux/console.h>
#include <linux/init.h>
#include <asm/console.h>
#include <asm/platform.h>

int gflux_cons_install_boot_stdio(void)
{
	return gflux_install_stdio();
}

static void gflux_cons_write(struct console *con, const char *text, unsigned int len)
{
	gflux_console_write(text, len);
}

static struct console gflux_console = {
	.name = "gflux",
	.write = gflux_cons_write,
	.flags = CON_PRINTBUFFER,
	.index = -1,
};

static int __init gflux_console_init(void)
{
	register_console(&gflux_console);
	return 0;
}
core_initcall(gflux_console_init);
