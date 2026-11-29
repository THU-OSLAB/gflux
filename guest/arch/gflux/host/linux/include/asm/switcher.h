/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_GFLUX_LINUX_SWITCHER_H
#define _ASM_GFLUX_LINUX_SWITCHER_H

/* Guest side of the host switcher; see kernel/switcher.c. */
struct pt_regs;
#include <gflux/linux/switcher.h>
#include <asm/page.h>
#include <asm/host_signal.h>

/* The host module pins one page per guest CPU. */
union gflux_thread_page {
	struct gflux_thread_state state;
	char page[PAGE_SIZE];
};

extern union gflux_thread_page gflux_thread_pages[];

void gflux_thread_state_attach(int cpu);
void gflux_thread_state_init(int cpu);
void gflux_send_ipi(int cpu, int ipi);
void gflux_defer_signal_delivery(int cpu);
void gflux_timer_set(unsigned long long ns);
void gflux_dispatch_vector(struct pt_regs *regs, unsigned int vector);
void gflux_user_syscall(struct pt_regs *regs);

#endif
