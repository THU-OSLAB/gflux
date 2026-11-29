// SPDX-License-Identifier: GPL-2.0
#include <linux/signal.h>
#include <asm/host_irq.h>
#include <asm/unistd.h>
#include <flux/host_abi.h>
#include "syscall.h"

/* The Linux x86-64 rt_sigprocmask wire mask is one unsigned long. Blocking
 * both asynchronous IRQ sources in one syscall also captures the previous
 * enable state without a signal arriving between query and disable.
 */
static const unsigned long irq_mask = BIT(FLUX_WORKER_IRQ_SIGNAL - 1) |
				      BIT(FLUX_WORKER_TIMER_SIGNAL - 1);

static unsigned long update_mask(int how, const unsigned long *set)
{
	unsigned long old;

	if (host_syscall(__NR_rt_sigprocmask, how, set, &old, sizeof(old)))
		__builtin_trap();
	return !(old & irq_mask);
}

unsigned long flux_host_irq_flags(void)
{
	return update_mask(SIG_BLOCK, NULL);
}

unsigned long flux_host_irq_save(void)
{
	return update_mask(SIG_BLOCK, &irq_mask);
}

void flux_host_irq_enable(void)
{
	update_mask(SIG_UNBLOCK, &irq_mask);
}

long flux_host_irq_post(int fd, unsigned int vector)
{
	return host_syscall(__NR_ioctl, fd, FLUX_WORKER_IRQ_POST, vector);
}

/* Returns zero when drained, or the highest pending vector plus one. */
long flux_host_irq_claim(int fd)
{
	return host_syscall(__NR_ioctl, fd, FLUX_WORKER_IRQ_CLAIM, 0);
}
