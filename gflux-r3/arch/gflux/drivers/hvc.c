// SPDX-License-Identifier: GPL-2.0
/* gFlux device transport only. Unmodified Linux hvc/N_TTY own TTY semantics. */
#include <linux/console.h>
#include <linux/init.h>
#include <linux/interrupt.h>
#include <linux/irq.h>
#include <asm/platform.h>
#include <uapi/asm/gflux_boot.h>
#include "hvc_console.h"

static long console_service(unsigned long operation, unsigned long first, unsigned long second)
{
	long result = operation;

	asm volatile("int %3" : "+a"(result) : "D"(first), "S"(second),
		"i"(GFLUX_SERVICE_VECTOR) : "memory", "cc");
	return result;
}

static int gflux_hvc_get(u32 term, char *buffer, int count)
{
	return console_service(GFLUX_SERVICE_CONSOLE_READ, (unsigned long)buffer,
		min(count, 256));
}

static int gflux_hvc_put(u32 term, const char *buffer, int count)
{
	return console_service(GFLUX_SERVICE_CONSOLE_WRITE, (unsigned long)buffer,
		min(count, 256));
}

static int gflux_hvc_open(struct hvc_struct *hp, int irq)
{
	int ret = notifier_add_irq(hp, irq);

	if (ret)
		return ret;
	ret = console_service(GFLUX_SERVICE_CONSOLE_NOTIFY, 1, 0);
	if (ret)
		notifier_del_irq(hp, irq);
	return ret;
}

static void gflux_hvc_close(struct hvc_struct *hp, int irq)
{
	console_service(GFLUX_SERVICE_CONSOLE_NOTIFY, 0, 0);
	notifier_del_irq(hp, irq);
}

static const struct hv_ops gflux_hvc_ops = {
	.get_chars = gflux_hvc_get,
	.put_chars = gflux_hvc_put,
	.notifier_add = gflux_hvc_open,
	.notifier_del = gflux_hvc_close,
	.notifier_hangup = gflux_hvc_close,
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
	int irq = irq_alloc_desc(NUMA_NO_NODE);

	if (irq < 0)
		return irq;
	irq_set_chip_and_handler(irq, &dummy_irq_chip, handle_simple_irq);
	hp = hvc_alloc(0, irq, &gflux_hvc_ops, 256);
	if (IS_ERR(hp)) {
		irq_free_desc(irq);
		return PTR_ERR(hp);
	}
	hp->flags = IRQF_NO_THREAD;
	gflux_console_irq = irq;
	hvc_resize(hp, ws);
	pr_info("gflux native TTY ready: hvc0 receive_irq=%d\n", irq);
	return 0;
}
device_initcall(gflux_hvc_init);
