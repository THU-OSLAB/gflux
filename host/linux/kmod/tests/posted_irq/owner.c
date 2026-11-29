// SPDX-License-Identifier: GPL-2.0
#include <linux/atomic.h>
#include <linux/hrtimer.h>
#include <linux/module.h>
#include <asm/apic.h>
#include <asm/irq_vectors.h>
#include "posted_irq.h"
#include "symbols.h"

static struct flux_posted_irq irq;
static atomic_t posted_owner_hits = ATOMIC_INIT(0);
static struct hrtimer sender;

static enum hrtimer_restart send_background_ipis(struct hrtimer *timer)
{
	apic->send_IPI_allbutself(POSTED_INTR_WAKEUP_VECTOR);
	apic->send_IPI_self(POSTED_INTR_WAKEUP_VECTOR);
	hrtimer_forward_now(timer, ms_to_ktime(2));
	return HRTIMER_RESTART;
}

static void posted_owner_irq(void)
{
	atomic_inc(&posted_owner_hits);
	flux_posted_irq_forward(&irq);
}

static int __init owner_init(void)
{
	int ret = flux_compat_symbols_init();

	if (ret)
		return ret;
	ret = flux_posted_irq_claim(&irq, posted_owner_irq);
	if (ret)
		return ret;
	hrtimer_init(&sender, CLOCK_MONOTONIC, HRTIMER_MODE_REL);
	sender.function = send_background_ipis;
	hrtimer_start(&sender, ms_to_ktime(2), HRTIMER_MODE_REL);
	return 0;
}

static void __exit owner_exit(void)
{
	hrtimer_cancel(&sender);
	flux_posted_irq_release(&irq);
	pr_info("POSTED_STRESS_DONE hits=%d\n",
		atomic_read(&posted_owner_hits));
}

module_init(owner_init);
module_exit(owner_exit);
MODULE_LICENSE("GPL");
