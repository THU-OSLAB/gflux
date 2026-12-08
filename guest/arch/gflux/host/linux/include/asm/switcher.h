/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_GFLUX_LINUX_SWITCHER_H
#define _ASM_GFLUX_LINUX_SWITCHER_H

/* Host/linux side of the shared guest switcher; see kernel/switcher.c. */
#define GFLUX_HOST_KERNEL_EXCEPTIONS 0
#define GFLUX_HOST_PUBLISHES 1

#include <asm/host_signal.h>
#include <asm/page.h>

#include <gflux/linux/switcher.h>

struct pt_regs;
struct vm_area_struct;

/* The host module pins one page per guest CPU. */
union gflux_thread_page {
	struct gflux_thread_state state;
	char page[PAGE_SIZE];
};

extern union gflux_thread_page gflux_thread_pages[];

void gflux_thread_state_attach(int cpu);
void gflux_relax_events(void);
void gflux_thread_state_init(int cpu);
void gflux_send_ipi(int cpu, int ipi);
void gflux_defer_signal_delivery(int cpu);
void gflux_timer_set(unsigned long long ns);
void gflux_dispatch_vector(struct pt_regs *regs, unsigned int vector);
void gflux_user_syscall(struct pt_regs *regs);
struct gflux_thread_state *gflux_user_exit(struct pt_regs *regs, unsigned long cookie);
void gflux_host_state_register(struct gflux_thread_state *state);
void gflux_host_post(int cpu, unsigned int vector);
void gflux_host_halt(void);
void gflux_host_publish(struct gflux_thread_state *state);
void gflux_record_publish_retries(const struct gflux_run_publish *run);
bool gflux_host_publish_retry(unsigned long address);
void gflux_user_page_fault(struct pt_regs *regs, unsigned long address,
			   unsigned long error, bool publish_slow);

#endif
