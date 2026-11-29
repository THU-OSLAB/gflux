// SPDX-License-Identifier: GPL-2.0
#include <linux/cpu.h>
#include <linux/poll.h>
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

#ifndef CONFIG_GFLUX_UINTR
static int irq_signal_fd __ro_after_init;

void __init flux_host_idle_init(void)
{
	long fd = host_syscall(__NR_signalfd4, -1, &irq_mask, sizeof(irq_mask),
			       O_NONBLOCK | O_CLOEXEC);

	if (fd < 0)
		panic("cannot create worker IRQ wait fd: %ld", fd);
	irq_signal_fd = fd;
}

void arch_cpu_idle(void)
{
	struct pollfd wait = { .fd = irq_signal_fd, .events = POLLIN };
	long ret;

	/*
	 * The idle loop checked the runqueue with IRQ signals blocked. Poll
	 * observes the calling worker's pending signals without consuming
	 * their siginfo; local_irq_enable() in default_idle_call delivers them.
	 */
	ret = host_syscall(__NR_poll, &wait, 1, -1);
	if (ret != -EINTR && (ret != 1 || !(wait.revents & POLLIN)))
		panic("worker IRQ wait failed: %ld events %#x", ret, wait.revents);
}
#endif
