// SPDX-License-Identifier: GPL-2.0
/* guest-local idle eligibility and transfer of its host CPU to host. */
#include <linux/sched/cputime.h>
#include <asm/idle.h>
#include <asm/host_call.h>
#include "sched.h"

bool gflux_guest_cpu_has_other_work(void)
{
	return READ_ONCE(this_rq()->nr_running) > 1;
}

void arch_cpu_idle(void)
{
	/* Linux reenables software IRQs on return. host retains pending events
	 * while handing this host_cpu to another resident or waiting in HLT.
	 */
	if (gflux_abi_syscall2(GFLUX_HOST_SYSCALL_CPU_IDLE, 0, 0))
		__builtin_trap();
}
