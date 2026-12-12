/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_GFLUX_LINUX_HOST_SWITCHER_H
#define _ASM_GFLUX_LINUX_HOST_SWITCHER_H

/* Host/linux side of the guest switcher; the shared interface and the
 * per-CPU state page are in asm/switcher.h.
 */
#define GFLUX_HOST_KERNEL_EXCEPTIONS 0
#define GFLUX_HOST_PUBLISHES 1

#include <linux/types.h>

#include <gflux/linux/switcher.h>

long gflux_bind_aspace(int fd, unsigned int cmd, unsigned long key);
#ifdef CONFIG_RING2
long gflux_revoke_local(u32 key, unsigned long va, unsigned long pages, u64 epoch);
#endif

void gflux_defer_signal_delivery(int cpu);
void gflux_timer_set(unsigned long long ns);
void gflux_host_publish(struct gflux_thread_state *state);
void gflux_record_publish_retries(const struct gflux_run_publish *run);
void gflux_record_publish_retry_range(unsigned long va, unsigned long nr);
bool gflux_host_publish_retry(unsigned long address);
void gflux_host_flush_pte_ops(void);

#endif /* _ASM_GFLUX_LINUX_HOST_SWITCHER_H */
