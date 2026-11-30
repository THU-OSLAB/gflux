// SPDX-License-Identifier: GPL-2.0
/*
 * Host/uos half of the shared guest switcher: the state page is registered
 * with host/uos and events are posted into its pending word.
 */
#include <linux/kernel.h>

#include <asm/host_call.h>
#include <asm/switcher.h>

#include <gflux/linux/switcher.h>

void gflux_host_state_register(struct gflux_thread_state *state)
{
	long result = gflux_abi_syscall1(GFLUX_HOST_SYSCALL_SWITCHER_STATE,
					 (unsigned long)state);

	if (result)
		panic("cannot register the thread state of CPU %d: %ld",
		      (int)state->cpu, result);
}

void gflux_host_post(int cpu, unsigned int vector)
{
	BUG_ON(gflux_abi_post(cpu, vector));
}

void gflux_host_halt(void)
{
	BUG_ON(gflux_abi_syscall1(GFLUX_HOST_SYSCALL_HALT, 0));
}
