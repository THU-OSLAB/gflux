// SPDX-License-Identifier: GPL-2.0
#include <linux/atomic.h>
#include <linux/delay.h>
#include <linux/module.h>
#include "posted_irq.h"
#include "symbols.h"

static struct flux_posted_irq irq;
static atomic_t posted_client_hits = ATOMIC_INIT(0);
static bool fail_init;
module_param(fail_init, bool, 0444);

static void posted_client_irq(void)
{
	udelay(100);
	flux_posted_irq_forward(&irq);
	atomic_inc(&posted_client_hits);
}

static int __init client_init(void)
{
	int ret = flux_compat_symbols_init();

	if (ret)
		return ret;
	ret = flux_posted_irq_claim(&irq, posted_client_irq);
	if (ret)
		return ret;
	if (fail_init) {
		flux_posted_irq_release(&irq);
		return -EINVAL;
	}
	return 0;
}

static void __exit client_exit(void)
{
	int stopped;

	flux_posted_irq_release(&irq);
	stopped = atomic_read(&posted_client_hits);
	msleep(5);
	if (stopped != atomic_read(&posted_client_hits))
		pr_err("POSTED_TEST_FAIL callback outlived release\n");
	else
		pr_info("POSTED_RELEASE_DRAIN_OK hits=%d\n", stopped);
}

module_init(client_init);
module_exit(client_exit);
MODULE_LICENSE("GPL");
