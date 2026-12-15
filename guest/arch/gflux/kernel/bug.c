// SPDX-License-Identifier: GPL-2.0
/* Guest BUG handling: kill the current task, panic in interrupts or with panic_on_oops. */
#include <linux/hardirq.h>
#include <linux/panic.h>
#include <linux/preempt.h>
#include <linux/sched/task.h>
#include <linux/signal.h>

#include <asm/bug.h>

void __noreturn gflux_bug_kill(void)
{
	if (in_interrupt() || in_nmi() || panic_on_oops)
		panic("BUG!");
	make_task_dead(SIGKILL);
}
