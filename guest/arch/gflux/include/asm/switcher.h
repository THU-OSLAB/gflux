/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_GFLUX_SWITCHER_H
#define _ASM_GFLUX_SWITCHER_H

/*
 * Guest side of the host switcher, shared by host/linux and host/uos; see
 * kernel/switcher.c. The host constants and host-only calls are declared by
 * the selected host in asm/host_switcher.h.
 */
#include <linux/compiler.h>
#include <linux/types.h>

#include <asm/host_switcher.h>
#include <asm/page.h>

#include <gflux/linux/switcher.h>

struct pt_regs;

/* The host pins one page per guest CPU. */
union gflux_thread_page {
	struct gflux_thread_state state;
	char page[PAGE_SIZE];
};

extern union gflux_thread_page gflux_thread_pages[];

void gflux_thread_state_attach(int cpu);
void gflux_relax_events(void);
void gflux_thread_state_init(int cpu);
void gflux_send_ipi(int cpu, int ipi);
void gflux_dispatch_vector(struct pt_regs *regs, unsigned int vector);
void gflux_user_syscall(struct pt_regs *regs);
struct gflux_thread_state *gflux_user_exit(struct pt_regs *regs, unsigned long cookie);
void gflux_host_state_register(struct gflux_thread_state *state);
void gflux_host_post(int cpu, unsigned int vector);
void gflux_host_halt(void);
void gflux_user_page_fault(struct pt_regs *regs, unsigned long address,
			   unsigned long error, bool publish_slow);
__noreturn void gflux_run_user(struct gflux_thread_state *state);
void gflux_kernel_entry(void);

#endif /* _ASM_GFLUX_SWITCHER_H */
