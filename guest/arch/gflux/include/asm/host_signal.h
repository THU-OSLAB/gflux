/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_GFLUX_HOST_SIGNAL_H
#define _ASM_GFLUX_HOST_SIGNAL_H

#include <linux/atomic.h>
#include <linux/cache.h>
#include <linux/llist.h>
#include <linux/types.h>
#include <gflux/signal.h>

/*
 * Queued host signal deferred to guest interrupt context. Populated by the
 * async-signal-safe producer (gflux_signal_handler) and freed by the consumer
 * (handle_signals) via gflux_sig_free().
 */
struct gflux_sig_entry {
	int sig_nr;
	int sig_code;
	unsigned long sig_addr;
	bool sig_has_info;
	int sig_info_errno;
	int sig_info_pid;
	unsigned int sig_info_uid;
	pid_t sig_target_pid;
	struct llist_node sig_node;
};

/*
 * Per-CPU lock-free signal queue. Cacheline-aligned so adjacent CPUs never
 * false-share @pending or @in_use during concurrent signal delivery.
 */
struct gflux_sig_list {
	struct llist_head pending;
	atomic64_t in_use;
	struct gflux_sig_entry slots[GFLUX_SIGNAL_STACK_SLOTS];
} ____cacheline_aligned_in_smp;

struct llist_node *gflux_sig_take_batch(int cpu);
void gflux_sig_free(int cpu, struct gflux_sig_entry *entry);
void gflux_control_bind(int fd);
void gflux_control_unbind(void);

#endif /* _ASM_GFLUX_HOST_SIGNAL_H */
